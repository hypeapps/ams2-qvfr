#include "mvr_pass.h"

#include <d3d11_4.h>
#include <wrl/client.h>

#include <nvapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "clones.h"
#include "common.h"
#include "context_hooks.h"
#include "diag.h"
#include "draw_probe.h"
#include "eye_consts.h"
#include "four_views.h"
#include "gpu.h"
#include "hook_prof.h"
#include "hooks.h"
#include "shots.h"
#include "mvr_pass_blit_ps.h"      // kMvrPassBlitPS
#include "mvr_pass_composite_four_ps.h"
#include "mvr_pass_color_in_ms_ps.h"   // kMvrPassColorInMsPS (B12)
#include "mvr_pass_color_out_ms_ps.h"  // kMvrPassColorOutMsPS
#include "mvr_pass_depth_in_ms_ps.h"   // kMvrPassDepthInMsPS
#include "mvr_pass_depth_ms_ps.h"      // kMvrPassDepthMsPS
#include "mvr_pass_depth_in_ps.h"  // kMvrPassDepthInPS
#include "mvr_pass_depth_ps.h"     // kMvrPassDepthPS (fxc from shaders/mvr_pass.hlsl)
#include "mvr_pass_mask_ps.h"   // kMvrPassMaskPS
#include "mvr_pass_vs.h"        // kMvrPassVS
#include "mvr_ps.h"
#include "mvr_patch.h"     // dxbc::kMvrVsMagic
#include "mvr_ps_patch.h"  // dxbc::kMvrPsMagic
#include "mvr_vs.h"
#include "samplers.h"
#include "sr_cb.h"
#include "sun_fx.h"

namespace qvfr::mvrpass {

void LogOddViewport(ID3D11DeviceContext* c, const D3D11_VIEWPORT& v, void* caller);  // below
bool OuterRSkipOn();  // below
const char* LiveWanted(int e);  // below

namespace {

using Microsoft::WRL::ComPtr;

// Engine layout (docs/mvr.md B5, B8): the task vtables (CPhase1Render, CPhase1BuildCommandThread; for MVR forward
// step 1 the eye group's CSSAORender, CPhase2Render and CPhase3Render) and their Execute and Finish come from the
// resolver.
using hooks::Id;
constexpr int kExecuteSlot = 0x48 / 8, kFinishSlot = 0x38 / 8;
constexpr int kVtSlots = 16;
constexpr int kOuterL = 0, kOuterR = 1, kFocusL = 2, kFocusR = 3;
constexpr int kMaxCopies = 48;   // two-slice copies (the G-buffer, the forward and the live track passes), the four views'
constexpr int kMaxViews = 128;
constexpr int kMaxTargets = 4;   // outer-size targets of the pass: 3 colors and the depth
constexpr int kMaxMasks = 2;     // targets of the tail (the sun masks)
constexpr int kShotImages = 2 * (kMaxTargets + kMaxMasks);
const char* const kEye[2] = {"L", "R"};

// PartWait: outer's pass began with no target bound (the game binds its G-buffer inside the task); the MVR part starts
// at the first bind or clear.
enum Part { PartNone, PartWait, PartMvr, PartTail };

bool g_installed = false;
std::atomic<bool> g_on{false};
std::atomic<bool> g_dead{false};
uintptr_t g_phase1Vt = 0, g_buildVt = 0;  // absolute vtable addresses
uintptr_t g_ssaoVt = 0, g_phase2Vt = 0, g_phase3Vt = 0;  // 0: their vtables did not match (no early step)
int g_early = 0;  // [debug] mvr_early and its hotkey (mvr_pass.h)
ID3D11DeviceContext* g_testCtx = nullptr;
CloneFn g_cloneFn = nullptr;
JitterFn g_jitterFn = nullptr;
uint32_t g_gen = 0;
uint64_t g_frame = 0;
bool g_enabled = false;  // this frame
// A game shader the patch refused because it declares a slot MVR binds (VS or PS constant buffer 3, PS t21..) drew in
// an MVR pass: MVR stays off for the session (render thread).
bool g_slotOff = false;
uint64_t g_slotDraws = 0;

ID3D11DeviceContext* Imm() { return g_testCtx ? g_testCtx : gpu::Context(); }

// The focus clone of an engine target (bound as it is: clones::Original gives the engine's texture behind a clone).
// B20 K2: the sizes of this VR session (SetSizes): the game's render size, outer's and focus's.
struct Sizes {
    uint32_t gw = 0, gh = 0, ow = 0, oh = 0, fw = 0, fh = 0;
};
Sizes g_sz;
// S2.2 (DLSS SR in quad views): the scene phases' render sizes (SetSceneSizes; ow 0 = no SR) and whether the groups
// use them in this frame (SetSrActive).
Sizes g_scene;
bool g_srActive = false;
bool SrScene() { return g_srActive && g_scene.ow && g_scene.fw; }
// The sizes outer's and focus's G-buffers have in this frame: the render sizes while DLSS SR runs, else the views'.
Sizes Cur() {
    Sizes s = g_sz;
    if (SrScene()) {
        s.ow = g_scene.ow;
        s.oh = g_scene.oh;
        s.fw = g_scene.fw;
        s.fh = g_scene.fh;
    }
    return s;
}
// With DLSS SR the scene phase's focus clone (else the view-size one: a texture without a scene clone, or focus's
// render size equal to its view size).
ID3D11Texture2D* FocusClone(ID3D11Resource* r) {
    if (!r) return nullptr;
    if (g_cloneFn) return g_cloneFn(r);
    ID3D11Resource* o = (ID3D11Resource*)clones::Original(r);
    if (SrScene())
        if (ID3D11Texture2D* t = clones::CloneOf(o, clones::FocusScene)) return t;
    return clones::CloneOf(o, clones::Focus);
}
bool FocusSwapped() {
    if (g_cloneFn) return true;
    return clones::SwappedIn(clones::Focus) || (SrScene() && clones::SwappedIn(clones::FocusScene));
}
OriginalFn g_origFn = nullptr;  // the smoke's stand-in for clones::Original
// The engine's texture behind a bound one (an outer clone in the corner layout), or `r` itself.
ID3D11Resource* EngineOf(ID3D11Resource* r) {
    if (!r) return nullptr;
    if (g_origFn) return g_origFn(r);
    if (g_cloneFn) return r;
    return (ID3D11Resource*)clones::Original(r);
}
// Outer and focus both at the game's size: focus has clones of its own at that size (clones::SetFocusOwn, SetSizes).
bool g_focusOwn = false;
// Outer smaller than the game's size in an axis: outer draws into its own clones (with DLSS SR its scene clones).
bool OuterCloned() {
    const Sizes s = Cur();
    return s.gw && (s.ow != s.gw || s.oh != s.gh);
}
// Focus at the game's size in both axes with outer smaller: it draws into the engine's textures.
bool FocusAtGame() {
    const Sizes s = Cur();
    return s.gw && s.fw == s.gw && s.fh == s.gh && OuterCloned();
}
// What focus's work draws into for the engine target behind `r`: its focus clone, or with focus at the game's size the
// engine's texture itself (not referenced: the engine holds it).
ID3D11Texture2D* FocusTarget(ID3D11Resource* r) {
    if (!r) return nullptr;
    ID3D11Resource* e = EngineOf(r);
    if (ID3D11Texture2D* t = FocusClone(e)) return t;
    if (!FocusAtGame() || !e) return nullptr;
    ComPtr<ID3D11Texture2D> t;
    if (FAILED(e->QueryInterface(IID_PPV_ARGS(&t)))) return nullptr;
    return t.Get();
}
// B12 step 5: the slice of the engine target's array that is focus's clone for `eye` (0: a clone of its own).
SliceFn g_sliceFn = nullptr;  // the smoke's stand-in for clones::FocusSlice
SliceFn g_viewSliceFn = nullptr;  // and for the slice of the view-size clone (null: g_sliceFn)
NativeFn g_viewTwinFn = nullptr;  // the smoke's: focus R has a view-size clone of its own, else it is asked for (null: always)
int FocusSliceOf(ID3D11Resource* orig, int eye, uint32_t* w = nullptr, uint32_t* h = nullptr) {
    if (!orig) return 0;
    if (g_cloneFn) return g_sliceFn ? g_sliceFn(orig, eye, w, h) : 0;
    return clones::FocusSlice((ID3D11Resource*)clones::Original(orig), eye, w, h);
}
// The same for the texture FocusViewTarget gives: with DLSS SR FocusSliceOf's is the scene clone's slice.
int FocusViewSliceOf(ID3D11Resource* orig, int eye) {
    if (!orig) return 0;
    if (g_cloneFn) return g_viewSliceFn ? g_viewSliceFn(orig, eye, nullptr, nullptr) : FocusSliceOf(orig, eye);
    return clones::FocusSlice((ID3D11Resource*)clones::Original(orig), eye, nullptr, nullptr, true);
}
// Focus R's FocusViewTarget is another image than focus L's; if not, its own is asked for (made at the next frame start).
bool ViewTwinReady(ID3D11Resource* orig) {
    ID3D11Resource* e = EngineOf(orig);
    if (g_cloneFn) return !g_viewTwinFn || g_viewTwinFn(e);
    if (clones::HasTwin(e, true)) return true;
    clones::WantTwin(e, true);
    return false;
}
bool FrameJitter(float j[2]) { return g_jitterFn && g_jitterFn(j); }
// B20 K5: an array of the game's size whose outer clone is its own slice 0 (outer's corner w x h): the multisampled
// forward targets in the corner layout (clones::OuterSlice; the smoke's stand-in).
OuterSliceFn g_outerSliceFn = nullptr;
bool OuterSliceOf(ID3D11Resource* r, uint32_t* w, uint32_t* h) {
    if (!r) return false;
    if (g_outerSliceFn) return g_outerSliceFn(r, w, h);
    if (g_cloneFn) return false;
    return clones::OuterSlice(r, w, h);
}

thread_local bool t_pass = false;      // the MVR part of a pass runs on this thread
thread_local bool t_internal = false;  // the module's own D3D11 calls
thread_local uint8_t* t_focusTask = nullptr;  // focus L's CPhase1Render running in a shot frame
thread_local uint8_t* t_fillTask = nullptr;   // overwrite mode: a focus CPhase1Render whose clones get the stash after it
thread_local int t_fillEye = -1;
thread_local bool t_fillDepth = true;
thread_local uint8_t* t_fwdFocusTask = nullptr;  // focus L's CPhase3Render in a forward test shot frame (B9c)
thread_local const char* t_step = nullptr;       // the step of a pass's end running now (named in a fault's log line)

void Fail(const char* where, unsigned long code);

template <class F>
void Protect(const char* where, F&& f) {
    unsigned long code = 0;
    __try {
        f();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Fail(where, code);
    }
}

// A step whose fault only loses it (true: it ran to the end).
template <class F>
bool Guard(F&& f) {
    __try {
        f();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct Internal {  // nests (B20 K2: a depth pass inside the copy back)
    bool prev;
    Internal() : prev(t_internal) { t_internal = true; }
    ~Internal() { t_internal = prev; }
};

std::string NvErr(NvAPI_Status s) {
    NvAPI_ShortString msg = {};
    NvAPI_GetErrorMessage(s, msg);
    char buf[96];
    snprintf(buf, sizeof(buf), "%s (%d)", msg, (int)s);
    return buf;
}

D3D11_TEXTURE2D_DESC DescOf(ID3D11Resource* r, bool* ok = nullptr) {
    D3D11_TEXTURE2D_DESC d{};
    ComPtr<ID3D11Texture2D> t;
    const bool got = r && SUCCEEDED(r->QueryInterface(IID_PPV_ARGS(&t)));
    if (got) t->GetDesc(&d);
    if (ok) *ok = got;
    return d;
}
// DescOf with the size outer's work sees (B20 K5: an outer slice array's corner, else the texture's).
D3D11_TEXTURE2D_DESC SeenDescOf(ID3D11Resource* r, bool* ok = nullptr) {
    D3D11_TEXTURE2D_DESC d = DescOf(r, ok);
    uint32_t w = 0, h = 0;
    if (d.ArraySize >= 3 && OuterSliceOf(r, &w, &h)) {
        d.Width = w;
        d.Height = h;
    }
    return d;
}

bool SameLayout(const D3D11_TEXTURE2D_DESC& a, const D3D11_TEXTURE2D_DESC& b) {
    return a.Width == b.Width && a.Height == b.Height && a.MipLevels == b.MipLevels && a.ArraySize == b.ArraySize &&
           a.Format == b.Format && a.SampleDesc.Count == b.SampleDesc.Count &&
           a.SampleDesc.Quality == b.SampleDesc.Quality && a.BindFlags == b.BindFlags;
}

// Depth formats: the typeless texture's DSV and SRV formats (unknown: no SRV, the corner cannot be read).
void DepthFormats(DXGI_FORMAT f, DXGI_FORMAT& dsv, DXGI_FORMAT& srv) {
    dsv = srv = DXGI_FORMAT_UNKNOWN;
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS: dsv = DXGI_FORMAT_D32_FLOAT; srv = DXGI_FORMAT_R32_FLOAT; break;
        case DXGI_FORMAT_R24G8_TYPELESS: dsv = DXGI_FORMAT_D24_UNORM_S8_UINT; srv = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; break;
        case DXGI_FORMAT_R16_TYPELESS: dsv = DXGI_FORMAT_D16_UNORM; srv = DXGI_FORMAT_R16_UNORM; break;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            dsv = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
            srv = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            break;
        default: break;
    }
}

// ---------------------------------------------------------------- the module's own D3D11 objects

struct Gpu {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext1> c1;
    ComPtr<ID3D11Multithread> lock;  // Direct3D's own, for SetViewMode
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> psDepth, psMask, psDepthIn, psBlit;
    ComPtr<ID3D11PixelShader> psColorInMs, psColorOutMs, psDepthInMs, psDepthMs;  // B12: per sample
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11DepthStencilState> dssWrite, dssOff;
    ComPtr<ID3D11RasterizerState> rs;
    ComPtr<ID3D11Buffer> rowsCb, maskCb, depthCb;
    ComPtr<ID3D11Buffer> compositeCb;  // PSComposite's rows in PS slot 3
    ComPtr<ID3D11PixelShader> psCompositeFour;  // for the four views; null: not made
    ComPtr<ID3D11Buffer> compositeFourCb;
    ComPtr<ID3D11Buffer> psRowsCb;  // B9c: the patched pixel shaders' rows (S and O, UV scale, magic) in PS slot 3
    uint32_t depthCbData[8] = {};  // in depthCb: bias steps, slope scale (float bits), corner width, height, dilate
    ComPtr<ID3D11Buffer> keyRow, keyRows;  // OneViewIntoSlice1; null: not made
    bool failed = false;
    mvrvs::Api api = mvrvs::Api::None;  // how the device draws the second view
};
Gpu g_g;

bool EnsureGpu(ID3D11DeviceContext* c) {
    if (g_g.dev) return true;
    if (g_g.failed || !c) return false;
    Gpu& g = g_g;
    c->GetDevice(&g.dev);
    c->QueryInterface(IID_PPV_ARGS(&g.c1));
    c->QueryInterface(IID_PPV_ARGS(&g.lock));
    HRESULT hr = g.dev ? S_OK : E_FAIL;
    if (SUCCEEDED(hr)) hr = g.dev->CreateVertexShader(kMvrPassVS, sizeof(kMvrPassVS), nullptr, &g.vs);
    if (SUCCEEDED(hr)) hr = g.dev->CreatePixelShader(kMvrPassDepthPS, sizeof(kMvrPassDepthPS), nullptr, &g.psDepth);
    if (SUCCEEDED(hr)) hr = g.dev->CreatePixelShader(kMvrPassMaskPS, sizeof(kMvrPassMaskPS), nullptr, &g.psMask);
    if (SUCCEEDED(hr))
        hr = g.dev->CreatePixelShader(kMvrPassDepthInPS, sizeof(kMvrPassDepthInPS), nullptr, &g.psDepthIn);
    if (SUCCEEDED(hr)) hr = g.dev->CreatePixelShader(kMvrPassBlitPS, sizeof(kMvrPassBlitPS), nullptr, &g.psBlit);
    if (SUCCEEDED(hr))
        hr = g.dev->CreatePixelShader(kMvrPassColorInMsPS, sizeof(kMvrPassColorInMsPS), nullptr, &g.psColorInMs);
    if (SUCCEEDED(hr))
        hr = g.dev->CreatePixelShader(kMvrPassColorOutMsPS, sizeof(kMvrPassColorOutMsPS), nullptr, &g.psColorOutMs);
    if (SUCCEEDED(hr))
        hr = g.dev->CreatePixelShader(kMvrPassDepthInMsPS, sizeof(kMvrPassDepthInMsPS), nullptr, &g.psDepthInMs);
    if (SUCCEEDED(hr)) hr = g.dev->CreatePixelShader(kMvrPassDepthMsPS, sizeof(kMvrPassDepthMsPS), nullptr, &g.psDepthMs);
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (SUCCEEDED(hr)) hr = g.dev->CreateSamplerState(&sd, &g.sampler);
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = TRUE;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    if (SUCCEEDED(hr)) hr = g.dev->CreateDepthStencilState(&dd, &g.dssWrite);
    dd.DepthEnable = FALSE;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    if (SUCCEEDED(hr)) hr = g.dev->CreateDepthStencilState(&dd, &g.dssOff);
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (SUCCEEDED(hr)) hr = g.dev->CreateRasterizerState(&rd, &g.rs);
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = mvrvs::kCbRows * 4 * sizeof(float);
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.Usage = D3D11_USAGE_DEFAULT;
    if (SUCCEEDED(hr)) hr = g.dev->CreateBuffer(&bd, nullptr, &g.rowsCb);
    bd.ByteWidth = 8 * sizeof(float);
    if (SUCCEEDED(hr)) hr = g.dev->CreateBuffer(&bd, nullptr, &g.maskCb);
    bd.ByteWidth = dxbc::kMvrPsRows * 4 * sizeof(float);
    if (SUCCEEDED(hr)) hr = g.dev->CreateBuffer(&bd, nullptr, &g.psRowsCb);
    bd.ByteWidth = mvrps::kCompositeRows * 4 * sizeof(float);
    if (SUCCEEDED(hr)) hr = g.dev->CreateBuffer(&bd, nullptr, &g.compositeCb);
    {
        std::vector<uint8_t> code;
        bd.ByteWidth = 8 * 4 * sizeof(float);
        if (dxbc::ViewFromVertexShader(kMvrPassCompositeFourPS, sizeof(kMvrPassCompositeFourPS), code, nullptr) &&
            SUCCEEDED(g.dev->CreateBuffer(&bd, nullptr, &g.compositeFourCb)))
            g.dev->CreatePixelShader(code.data(), code.size(), nullptr, &g.psCompositeFour);
    }
    bd.ByteWidth = 8 * sizeof(uint32_t);
    const uint32_t zero[8] = {};
    const D3D11_SUBRESOURCE_DATA init{zero, 0, 0};
    if (SUCCEEDED(hr)) hr = g.dev->CreateBuffer(&bd, &init, &g.depthCb);
    memset(g.depthCbData, 0, sizeof(g.depthCbData));
    bd.ByteWidth = fourviews::kVsRows * 16;
    if (SUCCEEDED(hr) && SUCCEEDED(g.dev->CreateBuffer(&bd, nullptr, &g.keyRows))) {
        bd.ByteWidth = 16;
        g.dev->CreateBuffer(&bd, nullptr, &g.keyRow);
    }
    g.api = mvrvs::DeviceApi(g.dev.Get());
    if (FAILED(hr)) {
        Log("MVR G-buffer: ERROR: the module's D3D11 objects could not be made (0x%08lX); off for this device",
            (unsigned long)hr);
        g_g = Gpu{};
        g_g.failed = true;
        return false;
    }
    return true;
}

// A PS constant buffer slot with its D3D11.1 range: the game binds through PSSetConstantBuffers1 with offsets into one
// large buffer (the sky dome's _GLOBAL_ in slot 0, B12), so a restore without the range makes its next draw read the
// buffer's start (the dark sky of B12 build 1).
struct PsCb {
    ID3D11Buffer* b = nullptr;
    UINT first = 0, num = 0;
    void Save(ID3D11DeviceContext* c, UINT slot) {
        if (g_g.c1)
            g_g.c1->PSGetConstantBuffers1(slot, 1, &b, &first, &num);
        else
            c->PSGetConstantBuffers(slot, 1, &b);
    }
    // Sets it back and releases the reference.
    void Restore(ID3D11DeviceContext* c, UINT slot) {
        if (g_g.c1 && b && (first || num))
            g_g.c1->PSSetConstantBuffers1(slot, 1, &b, &first, &num);
        else
            c->PSSetConstantBuffers(slot, 1, &b);
        if (b) b->Release();
        b = nullptr;
    }
};

// The state the module's own passes change (sun_fx's set plus the targets, the viewports and PS slot 0).
struct Saved {
    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nvp = 0;
    ID3D11InputLayout* il = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11VertexShader* vs = nullptr;
    ID3D11HullShader* hs = nullptr;
    ID3D11DomainShader* ds = nullptr;
    ID3D11GeometryShader* gs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    PsCb cb;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11SamplerState* sampler = nullptr;
    ID3D11BlendState* bs = nullptr;
    float blendFactor[4] = {};
    UINT sampleMask = 0;
    ID3D11DepthStencilState* dss = nullptr;
    UINT stencilRef = 0;
    ID3D11RasterizerState* rs = nullptr;

    void Save(ID3D11DeviceContext* c) {
        c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, &dsv);
        nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        c->RSGetViewports(&nvp, vp);
        c->IAGetInputLayout(&il);
        c->IAGetPrimitiveTopology(&topo);
        c->VSGetShader(&vs, nullptr, nullptr);
        c->HSGetShader(&hs, nullptr, nullptr);
        c->DSGetShader(&ds, nullptr, nullptr);
        c->GSGetShader(&gs, nullptr, nullptr);
        c->PSGetShader(&ps, nullptr, nullptr);
        cb.Save(c, 0);
        c->PSGetShaderResources(0, 1, &srv);
        c->PSGetSamplers(0, 1, &sampler);
        c->OMGetBlendState(&bs, blendFactor, &sampleMask);
        c->OMGetDepthStencilState(&dss, &stencilRef);
        c->RSGetState(&rs);
    }
    // Inputs first: a saved target that is also the pass's input then binds without a hazard.
    void Restore(ID3D11DeviceContext* c) {
        c->PSSetShaderResources(0, 1, &srv);
        c->PSSetSamplers(0, 1, &sampler);
        cb.Restore(c, 0);
        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, dsv);
        c->RSSetViewports(nvp, vp);
        c->IASetInputLayout(il);
        c->IASetPrimitiveTopology(topo);
        c->VSSetShader(vs, nullptr, 0);
        c->HSSetShader(hs, nullptr, 0);
        c->DSSetShader(ds, nullptr, 0);
        c->GSSetShader(gs, nullptr, 0);
        c->PSSetShader(ps, nullptr, 0);
        c->OMSetBlendState(bs, blendFactor, sampleMask);
        c->OMSetDepthStencilState(dss, stencilRef);
        c->RSSetState(rs);
        auto rel = [](auto*& p) {
            if (p) p->Release();
            p = nullptr;
        };
        for (auto*& v : rtv) rel(v);
        rel(dsv);
        rel(il);
        rel(vs);
        rel(hs);
        rel(ds);
        rel(gs);
        rel(ps);
        rel(srv);
        rel(sampler);
        rel(bs);
        rel(dss);
        rel(rs);
    }
};

ID3D11Buffer* Slot3Rows();  // below

// One full-screen triangle with the module's VS into the bound targets over w x h.
void FullScreen(ID3D11DeviceContext* c, ID3D11PixelShader* ps, ID3D11DepthStencilState* dss, UINT w, UINT h) {
    Internal in;
    // B20 K4: the module's VS goes through the VS patch too (mvr_vs), so inside a pass in the corner layout (view 0's
    // key in VS slot 3) it would get view 0's transform into the corner, and with four views slot 3 holds other rows: empty
    // for the draw.
    ID3D11Buffer* const key = Slot3Rows();
    if (key) {
        ID3D11Buffer* none = nullptr;
        c->VSSetConstantBuffers(mvrvs::kCbSlot, 1, &none);
    }
    const D3D11_VIEWPORT vp{0, 0, (float)w, (float)h, 0, 1};
    c->RSSetViewports(1, &vp);
    c->IASetInputLayout(nullptr);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(g_g.vs.Get(), nullptr, 0);
    c->HSSetShader(nullptr, nullptr, 0);
    c->DSSetShader(nullptr, nullptr, 0);
    c->GSSetShader(nullptr, nullptr, 0);
    c->PSSetShader(ps, nullptr, 0);
    c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    c->OMSetDepthStencilState(dss, 0);
    c->RSSetState(g_g.rs.Get());
    OneViewNow(c);
    c->Draw(3, 0);
    if (key) c->VSSetConstantBuffers(mvrvs::kCbSlot, 1, &key);
}

float g_nearPlane = 0;  // SetNearPlane, metres (0: not known)
// The depth of slice 1's corner (w x h) into `dsv` (`ps`: PSDepth by default, PSDepthMs for a multisampled depth;
// `slice`: PSDepth's slice, 0 for outer's corner in the corner layout, B20 K2).
void DepthPass(ID3D11DeviceContext* c, ID3D11ShaderResourceView* src, ID3D11DepthStencilView* dsv, UINT w, UINT h,
               uint32_t biasUlps, float slope, bool dilate, ID3D11PixelShader* ps = nullptr, UINT slice = 1, float metres = 0) {
    Internal in;
    uint32_t v[8] = {biasUlps, 0, w, h, dilate ? 1u : 0u, slice, 0, 0};
    memcpy(&v[1], &slope, sizeof(slope));
    if (metres > 0) {
        memcpy(&v[6], &metres, sizeof(metres));
        memcpy(&v[7], &g_nearPlane, sizeof(g_nearPlane));
    }
    if (memcmp(v, g_g.depthCbData, sizeof(v)) != 0) {
        c->UpdateSubresource(g_g.depthCb.Get(), 0, nullptr, v, 0, 0);
        memcpy(g_g.depthCbData, v, sizeof(v));
    }
    Saved s;
    s.Save(c);
    PsCb cb1;
    cb1.Save(c, 1);
    c->OMSetRenderTargets(0, nullptr, dsv);
    c->PSSetShaderResources(0, 1, &src);
    ID3D11Buffer* cb = g_g.depthCb.Get();
    c->PSSetConstantBuffers(1, 1, &cb);
    FullScreen(c, ps ? ps : g_g.psDepth.Get(), g_g.dssWrite.Get(), w, h);
    ID3D11ShaderResourceView* none = nullptr;
    c->PSSetShaderResources(0, 1, &none);
    cb1.Restore(c, 1);
    s.Restore(c);
}

// B12: `src` sample by sample into `rtv` over w x h (`ps`: PSColorInMs or PSColorOutMs).
void ColorPassMs(ID3D11DeviceContext* c, ID3D11ShaderResourceView* src, ID3D11RenderTargetView* rtv, UINT w, UINT h,
                 ID3D11PixelShader* ps) {
    Internal in;
    Saved s;
    s.Save(c);
    c->OMSetRenderTargets(1, &rtv, nullptr);
    c->PSSetShaderResources(0, 1, &src);
    FullScreen(c, ps, g_g.dssOff.Get(), w, h);
    ID3D11ShaderResourceView* none = nullptr;
    c->PSSetShaderResources(0, 1, &none);
    s.Restore(c);
}

// A mask of outer read in the focus window into `rtv` (w x h): outer UV = origin + focus UV * scale. `ps`: PSMask by
// default, PSBlit for a color texture.
void MaskPass(ID3D11DeviceContext* c, ID3D11ShaderResourceView* src, ID3D11RenderTargetView* rtv, UINT w, UINT h,
              const float origin[2], const float scale[2], ID3D11PixelShader* ps = nullptr) {
    Internal in;
    const float k[8] = {origin[0], origin[1], scale[0], scale[1], 1.0f / w, 1.0f / h, 0, 0};
    c->UpdateSubresource(g_g.maskCb.Get(), 0, nullptr, k, 0, 0);
    Saved s;
    s.Save(c);
    c->OMSetRenderTargets(1, &rtv, nullptr);
    c->PSSetShaderResources(0, 1, &src);
    ID3D11SamplerState* smp = g_g.sampler.Get();
    c->PSSetSamplers(0, 1, &smp);
    ID3D11Buffer* cb = g_g.maskCb.Get();
    c->PSSetConstantBuffers(0, 1, &cb);
    FullScreen(c, ps ? ps : g_g.psMask.Get(), g_g.dssOff.Get(), w, h);
    ID3D11ShaderResourceView* none = nullptr;
    c->PSSetShaderResources(0, 1, &none);
    s.Restore(c);
}

// ---------------------------------------------------------------- two-slice copies of the pass's targets

struct Copy {
    ID3D11Resource* orig = nullptr;  // the game's texture as bound (only compared)
    ComPtr<ID3D11Texture2D> arr;
    D3D11_TEXTURE2D_DESC desc{};     // the game's
    ComPtr<ID3D11ShaderResourceView> depthSrv;  // depth: both slices
    bool depth = false;
    bool used = false;               // in the current pass
    bool filled = false;             // forward pass (B9c): both slices got their content at the first bind or clear
    bool pending = false;            // B12: bound, its content goes in before the next draw (unless a clear of all)
    ComPtr<ID3D11DepthStencilView> slice1Dsv;  // depth: slice 1 only (the forward pass's copy-in)
    ComPtr<ID3D11DepthStencilView> slice0Dsv;  // B20 K4: slice 0 only (the corner layout's copy-in of outer's depth)
    uint64_t lastFrame = 0;
    // B17: the game's texture is a two-slice array itself (clones::IsArray) and `arr` is it: slice 0 needs no copy in
    // or back.
    bool native = false;
    // B12, a multisampled color target of the forward pass: the game view's format (typed), slice 1 as a target (the
    // copy-in) and both slices for a shader (the corner out).
    DXGI_FORMAT viewFmt = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11RenderTargetView> slice1Rtv;
    ComPtr<ID3D11ShaderResourceView> colorSrv;
    // B12 step 5: slices of `arr` (3: the game's multisampled forward target as a three-slice array, mvr_ms_slices;
    // B20 K5b: the corner layout's copies with mvr_gbuffer_slices).
    UINT slices = 2;
    // B20 K5b: `arr` is the engine's three-slice array behind outer's clone `orig` (a G-buffer color), focus's clones its
    // slices 1 and 2: view 1 draws straight into focus's slice, slice 0 (the engine's views, used by no group) holds
    // view 0 whose corner goes back into outer's clone.
    bool fslice = false;
    // B20 K2: `arr`'s size (the slices' in the corner layout, else the game texture's) and, for a depth in the corner
    // layout, a view of the game texture (outer's clone) for the copy of slice 0's corner back.
    UINT aw = 0, ah = 0;
    ComPtr<ID3D11DepthStencilView> backDsv;
    // B20 K5: the size outer's work sees (an array whose outer clone is its slice 0: outer's corner; else desc's).
    UINT tw = 0, th = 0;
    uint64_t lastSeen = 0;  // the frame tw, th were read for an array
    // A target of another size than outer's that the live forward pass draws into with two views in this pass (its
    // focus clone is the same fraction of focus's size): view 1 in the corner of slice 1 at the clone's size.
    bool other = false;
    // The four views: a copy of their own passes (Pass::family) next to the one other passes have of the same texture.
    bool family = false;
    // The first of the slices the pass draws into: kRightBase for outer R's CForwardRender after outer L's forward pass drew
    // outer R and focus R (`arr`'s slices 2 and 3 are its views 0 and 1), else 0.
    UINT base = 0;
};
struct ViewMap {
    void* orig = nullptr;  // the game's view (only compared)
    int copy = -1;
    ComPtr<ID3D11View> arr;
    bool family = false;  // of a Copy::family
};
std::vector<Copy> g_copies;
std::vector<ViewMap> g_views;

void DropViewsOf(int k) {
    g_views.erase(std::remove_if(g_views.begin(), g_views.end(), [&](const ViewMap& m) { return m.copy == k; }),
                  g_views.end());
}

// ---------------------------------------------------------------- the pass and the stash of each eye

struct Pass {
    Part part = PartNone;
    int eye = -1;
    uint8_t* task = nullptr;
    uint32_t w = 0, h = 0, fw = 0, fh = 0;
    // B20 K2: the slices' size (w x h unless corner) and the corner layout: outer smaller than the slices, view 0 in
    // the top-left corner of slice 0 (outer's clones bound, the copies at the slices' size, viewports at outer's size
    // turned into the slices' while a patched VS draws; vpOuter: an unpatched VS draws, the viewport at outer's size).
    uint32_t sw = 0, sh = 0;
    bool corner = false, vpOuter = false;
    bool sr = false;  // S2.2: DLSS SR's render sizes (the scene sets)
    unsigned oddViewports = 0;  // viewports of other sizes set while a patched VS draws in the corner layout
    // B20 K5a (the run of 2026-11-14 20:24: view 0 squeezed, view 1 cut at outer's size): before a draw with two views
    // the bound viewport is checked once after each change that may move it (vpCheck); one at outer's size there is
    // set to the slices' (vpFixes; the first ones logged with what set it).
    bool vpCheck = false;
    unsigned vpFixes = 0;
    // The bound viewport's share of the slices (1, 1/2 or 1/4: the game's passes at a fraction of outer's size, as
    // 298 x 250 of 597 x 501 with DLSS SR): set where the viewport is mapped. A patched PS's screen constants are at
    // the full size, so it does not draw at a smaller share.
    float vpScale = 1;
    bool diag = false;      // B20 K5a: this pass's draws are logged (the first corner passes of the session)
    unsigned diagDraws = 0, diagOdd = 0, diagSeen = 0;  // logged, logged with another viewport, all checked
    bool mFilled = false, jitterKnown = false;
    int jitterTries = 0;
    float jit[2] = {};
    float rows[mvrvs::kCbRows][4] = {};  // VS slot 3 (mvr_vs.h); view 0's key row stays zero (off) until B20 K2
    // By instancing: VS slot 3 gets view 1's map to its whole clip space (window: sx, ox, sy, oy with the jitter) and the
    // key row with its slice (keySlice: as uploaded); rows above still give the PS rows. Viewport 1 is view 1's corner,
    // set before a two-view draw after each change that may move the viewports (vpCheck).
    bool inst = false;
    float window[4] = {};
    NvU32 keySlice = 0;
    UINT otherCw = 0, otherCh = 0;  // corner layout: the size of focus's clones of the targets of another size
    unsigned viewDraws = 0, keyOffDraws = 0, twinDraws = 0, lostDraws = 0;
    NvU32 views = 1;
    ID3D11Buffer* slot3 = nullptr;  // the game's binding of VS slot 3 (referenced)
    UINT slot3First = 0, slot3Num = 0;
    std::vector<std::pair<ID3D11Resource*, DXGI_FORMAT>> masks;  // tail targets (only compared)
    unsigned binds = 0, clears = 0, mapFailures = 0, mixed = 0, patchedSets = 0, plainSets = 0, cbRebinds = 0;
    unsigned cbGame = 0, viewsFailures = 0, lateBinds = 0, tailBinds = 0, copiedBack = 0, draws = 0, plainDraws = 0;
    unsigned lateStarts = 0;  // 1: the MVR part started at the task's first bind or clear (not at its start)
    unsigned nativeUsed = 0;  // B17: targets that were the game's own arrays (nothing copied back)
    unsigned waitBinds = 0;   // binds and clears of other sizes before it
    std::string tailSeq;      // the tail's binds and draws (logged for the first passes with late binds)
    unsigned tailDraws = 0;   // draws since the latest tail bind
    bool lateBound = false;   // the latest tail bind holds an outer-size target
    bool fourOne = false;     // one of the four views alone goes out now (OneViewIntoSlice1)
    unsigned lateDraws = 0;   // draws with an outer-size target bound in the tail (they would miss focus)
    bool failed = false;
    std::string why;
    double t0 = 0;
    // The forward pass (B9c): outer L's CPhase3Render in a forward test shot frame. Views per draw (VS and PS patched),
    // PS slot 3 and the focus copies of the screen textures in t21..t25 bound before each patched PS's draw.
    bool forward = false;
    bool vsPatched = false;          // the bound VS (VSSetShader hook)
    ID3D11Buffer* psSlot3 = nullptr;  // the game's binding of PS slot 3 at the start (referenced)
    unsigned psPatchedDraws = 0, psPlainDraws = 0, psOriginalDraws = 0, psUnknownDraws = 0, vsPlainDraws = 0;
    unsigned psCbRebinds = 0, srvMisses = 0, copyIns = 0;
    // B12: copies whose first use was a clear of all of them (no copy-in), multisampled targets (per-sample copies),
    // multisampled colors without a copy-in because the pass cleared its depth first (mvr_ms_color_skip).
    unsigned clearFills = 0, msTargets = 0, colorSkips = 0;
    bool depthCleared = false;  // a depth copy of this pass was cleared before its first use
    // B12 step 5: the slice view 1 draws into (renderTargetIndexOffset[1]): 2 in outer R's live forward pass on
    // three-slice arrays, else 1. sliceTargets: targets whose focus clone is that slice (no copy in or out).
    NvU32 viewSlice = 1;
    unsigned sliceTargets = 0, sliceClears = 0, focusDepthClears = 0;
    // The forward pass also binds targets of other sizes (in the game a 1/2 size f9 with its own depth, run of
    // 2026-11-07 12:44): MVR pauses while they are bound (the game's views, one view) and goes on at the next bind with
    // an outer-size target.
    bool paused = false;
    unsigned pauses = 0, pausedDraws = 0, pausedClears = 0;
    // The live pass draws into targets of another size with two views when their focus clones are the same fraction
    // of focus's size (mvr_forward_other): a bind of them pauses as above (otherCand: they qualify; the views as the
    // game bound them, alive while bound) and the first draw there maps them to copies (other: bound now, the VS rows
    // scaled by otherA, otherB to the clones' corner). otherWhy: why the latest such bind did not qualify.
    bool otherCand = false, other = false;
    UINT otherN = 0;
    ID3D11RenderTargetView* otherRtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* otherDsv = nullptr;
    UINT otherJit[4] = {};  // the sizes the engine divides the jitter by there: outer's target, focus's clone (0: none)
    double otherA = 0, otherB = 0;
    // In the corner layout (OtherWhy): outer's targets of another size (otherTw x otherTh, 1/2 or 1/4 of outer's size)
    // get copies at the slices' same share (otherAw x otherAh) with outer in the corner of slice 0; view 1's rows stay.
    UINT otherTw = 0, otherTh = 0, otherAw = 0, otherAh = 0;
    unsigned otherDraws = 0, otherMaps = 0, otherTargets = 0;
    unsigned composites = 0;  // CompositeDraw with a target of this pass
    std::string otherWhy;
    // B9d: the live forward pass (every frame, either eye): its corners go into focus's clones at the end.
    bool live = false;
    // O3: outer's CForwardRender (live too). The MVR part runs from the first bind of the eye's CPhase3Render color and
    // depth to the next bind of other targets; the rest of the task (velocity pass, TAA, the low-resolution targets)
    // draws as the game's. halfBound: a target at about half the game's size is bound with a depth (the low-resolution
    // transparent objects); halfDraws: draws there (one is the pass's own fill).
    bool fwdT = false;
    bool halfBound = false;
    unsigned halfDraws = 0;
    bool lateColorBound = false;  // after the MVR part: the forward color is bound again; its draws
    unsigned lateColorDraws = 0;
    // O3 with mvr_forward_transparent 2: the pair's copies whose slices still held the game's texture (keep0) and
    // focus's clone (keep1) at the start (no copy in; FwdKeep), the copy-ins so skipped. dsWritable: the bound depth is
    // not read-only; depthWritten: a draw of the MVR part wrote depth or stencil (or a clear), else the depth needs no
    // copy back or into focus's clone. backSkips, outSkips: those skipped.
    ID3D11Resource* keepOrig[2] = {};
    bool keep0[2] = {}, keep1[2] = {};
    unsigned keptIns = 0, backSkips = 0, outSkips = 0, dsChecks = 0;
    bool dsWritable = false, depthWritten = false;
    // Outer's CLiveTrackRender with MVR (mvr_livetrack_mvr): a forward-like pass whose view 1 draws focus's live track
    // map; at the end slice 1 (view 1's part of it) goes into focus's map (LtEnd).
    bool lt = false;
    bool ltDone = false;  // focus's map written at a draw that reads a target of the pass (LtLastDraw)
    // B9d run 5: the live track map of outer read in the focus window into a focus-size texture for view 1 (once per
    // forward pass, at the first draw whose PS reads it).
    bool liveTrackDone = false, liveTrackOk = false;
    bool liveTrackEarly = false;  // the map is focus's own from its early run (EarlyMapSrv)
    // B13 (mvr_gbuffer_ps): the G-buffer pass's draws of patched PS; psSlot3 holds the game's PS slot 3 from the first.
    bool gbufPsBound = false;
    unsigned gbufPsDraws = 0, gbufPsKept = 0;  // with view 1's rows; kept as before (they read globalTexture0..4)
    // The four views (mvr_four_views, below): the pass's copies are the four views' (family) and its draws go out with
    // `four` views now (0: as without them; 2: both outers, 4: focus too).
    bool family = false;
    unsigned four = 0;
    bool fourOuters = false;  // the live track pass where focus draws its own maps: view 0 plain, view 1 outer R
    bool fourMain = false;    // the MVR part went through with them
    bool fourTail = false;    // the tail (the sun's masks) goes on with both outers
    bool fourTried = false;   // the pass began with them
    bool fourPairs = false, fourAsk = false;  // its draws go by MVR (mvr_four_mvr), or only ask for the shaders of that way
    UINT base = 0;            // Copy::base of its copies
};
Pass g_p;
// The four views (below).
// Each eye's outer and focus lie next to each other in the four views' slices, so a pass of one eye finds its two views in
// two slices from kRightBase on.
constexpr UINT kRightBase = 2;
bool FourStarts(bool lt);
uint64_t g_four_lit = 0;  // the frame whose forward pass draws every view: outer R's SSAO and lights are done
bool FourGbufDepth(const Copy& cp);
bool FourDrewForward();
void FourForwardOut(ID3D11DeviceContext* c);
const char* FourBegin(ID3D11DeviceContext* c);
void FourStop(const char* why, bool here = false);
void FourLeave(ID3D11DeviceContext* c);
void FourKeep(ID3D11DeviceContext* c);
void FourTailClose(ID3D11DeviceContext* c);
void FourFinish(ID3D11DeviceContext* c);
void FourLtEnd(ID3D11DeviceContext* c);
void FourWatchTargets();
bool FourWatching();
void FourPassMs(double ms, bool four);
void FourFrameStart(bool clonesNew);
void FourRelease();
bool g_ltOuters = false;  // the live track pass draws the two outers only (focus's maps come from early runs)
bool g_drawHooks = false;  // every hook the four views need is in place
bool g_testVerify = false;  // the smoke's: FourVerify in every state track mode
int g_testFourFault = 0;   // the smoke's: an exception at the n-th draw with several views
NativeFn g_scratchFn = nullptr;  // the smoke's stand-in for clones::IsScratchArray
bool IsScratch(ID3D11Resource* r) { return g_scratchFn ? g_scratchFn(r) : clones::IsScratchArray(r); }
// The module's rows with view 0's key are in VS slot 3 now (the MVR part of a pass in the corner layout).
bool CornerKeyBound() { return t_pass && g_p.corner && !g_p.inst; }
// B20 K5a: viewport sizes compared within half a pixel (the clones' viewport fix scales 2117 to 1996.0001).
bool Near(float a, float b) { return std::fabs(a - b) < 0.5f; }
// A viewport at (0, 0) of fw x fh times k (1, 1/2 or 1/4; the game's rounding down or up of each axis) becomes tw x th
// times k with the same rounding. False: none of them (v as it was).
bool MapScaled(D3D11_VIEWPORT& v, uint32_t fw, uint32_t fh, uint32_t tw, uint32_t th, float* scale) {
    if (v.TopLeftX != 0 || v.TopLeftY != 0) return false;
    for (const float k : {1.0f, 0.5f, 0.25f}) {
        const float x = (float)fw * k, y = (float)fh * k;
        const bool xDown = Near(v.Width, std::floor(x)), xUp = Near(v.Width, std::ceil(x));
        const bool yDown = Near(v.Height, std::floor(y)), yUp = Near(v.Height, std::ceil(y));
        if (!(xDown || xUp) || !(yDown || yUp)) continue;
        v.Width = xDown ? std::floor((float)tw * k) : std::ceil((float)tw * k);
        v.Height = yDown ? std::floor((float)th * k) : std::ceil((float)th * k);
        if (scale) *scale = k;
        return true;
    }
    return false;
}
void CheckPassViewport(ID3D11DeviceContext* c, const char* where);  // below
struct Pass;
void DiagStart(Pass& p);                                              // below (B20 K5a diagnosis)
void DiagDraw(ID3D11DeviceContext* c, const char* what, int psKind);  // below

struct StashG {
    ID3D11Resource* orig = nullptr;  // the game's target as bound (only compared)
    ComPtr<ID3D11Texture2D> tex;     // the focus clone's layout
    D3D11_TEXTURE2D_DESC desc{};
    ComPtr<ID3D11DepthStencilView> dsv;
    bool depth = false;
    bool direct = false;  // B15: this frame's corner went straight into focus's clone (tex not written)
};
struct StashM {
    ID3D11Resource* orig = nullptr;
    ComPtr<ID3D11Texture2D> tex;  // outer's mask
    D3D11_TEXTURE2D_DESC desc{};
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;  // the game's RTV format
    ComPtr<ID3D11ShaderResourceView> srv;
    ID3D11Resource* rtvFor = nullptr;  // focus target of `rtv` (only compared)
    ComPtr<ID3D11RenderTargetView> rtv;
};
struct Stash {
    StashG g[kMaxTargets];
    int n = 0;
    StashM m[kMaxMasks];
    int nm = 0;
    bool valid = false;
    bool corner = false;  // B20 K2: from a pass in the corner layout
    uint64_t frame = 0;
    double sx = 1, ox = 0, sy = 1, oy = 0;
};
Stash g_stash[2];

struct Win {
    bool valid = false;
    uint64_t frame = 0;
    double sx = 1, ox = 0, sy = 1, oy = 0;
    uint32_t w = 0, h = 0;  // outer's target size (the game's render size)
};
Win g_win[2];
Win g_winPrev[2];  // the window of the last frame that had one (mvr_motion: the previous positions)
uint64_t g_fwdSkipFrame[2] = {};  // the frame in which the focus group skipped its own forward pass (mvr_motion)
struct FocusState {
    bool projected = false;
    uint64_t frame = 0;
    bool decided = false, skip = false;
    bool early = false;  // decided in outer's group, which also ran the group's SSAO (B9a)
    bool earlyLights = false;  // ... and its lights
    bool ssaoAgain = false;    // diagnosis (mode 4): the focus group runs its SSAO too
    bool refill = false;       // diagnosis (mode 5): the focus group gets the stash again at its G-buffer pass
    bool gbufSeen = false;     // the focus group's first G-buffer task (build or render) of the frame ran
};
FocusState g_focus[2];

// Counters per stats interval and for the session.
struct Reason {
    std::string text;
    uint64_t n = 0;
};
struct Stats {
    uint64_t frames = 0, passes[2] = {}, passFailed[2] = {}, skipped[2] = {}, own[2] = {}, fills = 0;
    uint64_t fillFailures = 0, masks = 0, jitterKnown = 0, jitterUnknown = 0, plainSets = 0, cbRebinds = 0;
    uint64_t cbGame = 0, mixed = 0, lateBinds = 0, mapFailures = 0, viewsFailures = 0;
    uint64_t lateStarts = 0, waitBinds = 0, lateDraws = 0;
    uint64_t switches[2] = {};  // the focus group's choice (from outer / own pass) differs from the previous frame's
    uint64_t overwrites[2] = {};  // overwrite mode: own pass run, then the stash on top
    // B9a: focus's SSAO and lights in outer's group (runs, CPU, engine faults, the focus group's tasks skipped).
    uint64_t earlyRuns[2] = {}, earlyFaults = 0, earlySkipped[2] = {};
    double earlyMs[2] = {};
    uint64_t earlyWaits = 0, earlyWaited = 0;  // waits for the recording workers, of them non-zero
    double earlyWaitMs = 0, earlyWaitMax = 0;
    std::vector<Reason> earlyReasons;
    double passMs[2] = {};
    std::vector<Reason> reasons;
    // B13: G-buffer draws of patched PS with view 1's rows, kept as before; live track maps read for view 1.
    uint64_t gbufPsDraws = 0, gbufPsKept = 0, liveTracks = 0, liveTrackFails = 0;
    // B15: targets whose corner went straight into focus's clone, through the stash, direct writes that failed.
    uint64_t direct[2] = {}, viaStash[2] = {}, directFails = 0;
    uint64_t sliceDirect[2] = {};  // B20 K5b: of the direct ones, colors focus reads in their slice (nothing written)
    // B17: targets of the MVR parts (0 G-buffer, 1 forward) that were the game's own arrays, that were copied back.
    uint64_t nativeT[2] = {}, copiedT[2] = {};
    uint64_t corner[2] = {}, oddViewports = 0;  // B20 K2: passes in the corner layout per eye
    uint64_t vpFixes[2] = {};  // B20 K5a: viewports set to the slices' before a draw (G-buffer, forward)
    uint64_t sr[2] = {};  // S2.2: passes at DLSS SR's render sizes per eye
    // By instancing (G-buffer, forward): passes, draws with doubled instances, of them with a doubled input layout,
    // draws with instances of their own and one view, draws whose instances could not be doubled.
    uint64_t instPasses[2] = {}, viewDraws[2] = {}, twinDraws[2] = {}, keyOffDraws[2] = {}, lostDraws[2] = {};
};
Stats g_st, g_tot;
std::string g_lastFail;  // the latest pass failure (logged once per text)
int g_tailLogs = 0;      // tails with late binds logged in this session
Mode g_mode = Mode::Skip;  // the diagnosis hotkey (mvr_pass.h)
int g_testBias = -1;  // smoke: overrides the settings when >= 0
float g_testSlope = 0;
bool g_testDilate = false;
// The conservative depth (mvr_pass.hlsl, PSDepth) in every mode but SkipRaw.
uint32_t DepthBias() {
    if (g_mode == Mode::SkipRaw) return 0u;
    return (uint32_t)(g_testBias >= 0 ? g_testBias : Cfg().mvrDepthBias);
}
float DepthSlope() {
    if (g_mode == Mode::SkipRaw) return 0.0f;
    return g_testBias >= 0 ? g_testSlope : Cfg().mvrDepthSlope;
}
bool DepthDilate() {
    if (g_mode == Mode::SkipRaw) return false;
    return g_testBias >= 0 ? g_testDilate : Cfg().mvrDepthDilate;
}
// How much farther (metres) a depth is that the engine's own matrices of another recording are tested against.
float DepthMetres() { return g_mode == Mode::SkipRaw || g_testBias >= 0 ? 0.0f : Cfg().mvrDepthMm * 0.001f; }
int g_lastSkip[2] = {-1, -1};  // the focus group's choice in its latest frame (-1: none yet)

void AddReason(std::vector<Reason>& v, const std::string& why) {
    for (Reason& r : v)
        if (r.text == why) {
            ++r.n;
            return;
        }
    if (v.size() < 16) v.push_back({why, 1});
}
void Own(int eye, const std::string& why) {
    ++g_st.own[eye];
    ++g_tot.own[eye];
    char b[160];
    snprintf(b, sizeof(b), "%s %s", kEye[eye], why.c_str());
    AddReason(g_st.reasons, b);
    AddReason(g_tot.reasons, b);
}

// The shot comparison (eye L): focus L's own pass vs the stash.
struct Shot {
    bool armed = false, reported = false;
    int base = -1;
    uint64_t frame = 0;
    bool outerDone = false, focusBefore = false, focusDone = false;
    Pass pass;  // outer L's (counters and rows; no references)
    int n = 0, nm = 0;
    ComPtr<ID3D11Texture2D> mask[kMaxMasks];  // ours at the focus mask's size
    std::vector<std::pair<std::string, unsigned>> plain;  // unpatched VS sets by DXBC checksum
};
Shot g_shot;
// The shot's image names and pair labels: the shots module reads them after the frame (the PNGs and comparisons run
// later), so they live apart from g_shot, which the next frame start resets.
char g_shotLabels[kMaxTargets + kMaxMasks][96] = {};
char g_shotNames[kShotImages][32] = {};

// The forward test (B9c, eye L): outer L's CPhase3Render with MVR in a shot frame, view 1's corner vs focus L's own
// forward pass. Its own state: the G-buffer comparison (g_shot) would make focus run its own G-buffer pass and stop the
// early SSAO and lights, which the forward pass needs in focus's clones.
struct FwdShot {
    bool armed = false, reported = false, outerDone = false, focusDone = false;
    int base = -1;
    uint64_t frame = 0;
    std::string why;  // why outer L's forward pass did not run with MVR
    Pass pass;        // its counters and rows (no references)
    double ms = 0;
    int n = 0;        // targets stashed
};
FwdShot g_fshot;
StashG g_fwd[kMaxTargets];  // the corners of slice 1 after the forward pass, in the focus size
int g_fwdN = 0;
ComPtr<ID3D11Texture2D> g_fourDepthIn[4];  // the four views' own depths on their way into the slices
ComPtr<ID3D11Texture2D> g_fwdDepthIn;  // focus's depth clone copied for a shader view (the copy-in)
ComPtr<ID3D11Texture2D> g_fwdDepthIn0;  // B20 K4: outer's depth clone the same for slice 0 in the corner layout
ComPtr<ID3D11Texture2D> g_fwdDepthInOther;  // the same for a depth of another size (Copy::other)
struct SrvClone {
    ComPtr<ID3D11ShaderResourceView> game, clone;  // clone null: the texture has no focus clone
    int eye = 0;  // whose: the focus eye's, kOwnImage: outer R's own copy (the four views)
};
constexpr int kOwnImage = 2;
std::vector<SrvClone> g_srvClones;  // the forward pass's screen texture views on focus's clones
constexpr size_t kSrvClonesMax = 64;
char g_fwdLabels[kMaxTargets][96] = {};
char g_fwdNames[2 * kMaxTargets][32] = {};
uint64_t g_earlyOk[2] = {};  // the frame of the eye's latest early SSAO and lights run without an engine fault

// MVR forward step 3 (B9d, mvr_pass.h): the live forward pass of each eye, the focus groups' skips, focus R's twins.
bool g_forwardOn = false;       // [debug] mvr_forward and its hotkey
int g_fwdDepth = 3;             // [debug] mvr_forward_depth and its hotkey (mvr_pass.h)
bool g_msColorSkip = true;      // [debug] mvr_ms_color_skip and its hotkey (mvr_pass.h)
bool g_msSlices = true;         // B12 step 5: [debug] mvr_ms_slices (restart only)
bool g_gbufSlices = true;       // B20 K5b: [debug] mvr_gbuffer_slices (restart only)
bool g_fwdOther = true;         // [debug] mvr_forward_other (restart only): Pass::otherCand
bool g_fwdOtherLogged = false;  // the first pass that drew a target of another size with two views
// Mode 3: per eye a conservative copy of the forward depth, bound in place of focus's depth clone while the focus
// group's velocity pass (an R16G16 target at the focus size) draws.
struct VelDepth {
    ID3D11Resource* orig = nullptr;  // the engine's depth texture (only compared)
    ComPtr<ID3D11Texture2D> tex;
    uint64_t frame = 0;
};
// A forward pass can bind more than one depth target (a write-only one next to the scene's depth): each gets its own
// copy, and the velocity pass's bind picks the one of the depth it binds.
constexpr int kVelDepths = 4;
using VelDepths = VelDepth[kVelDepths];
VelDepths g_vel[2];
// The entry for `orig` in this frame: the one that held it, else one not written in this frame. Null when all are taken.
VelDepth* VelSlot(VelDepths& set, ID3D11Resource* orig) {
    VelDepth* spare = nullptr;
    for (VelDepth& v : set) {
        if (v.orig == orig) return &v;
        if (!spare && v.frame != g_frame) spare = &v;
    }
    return spare;
}
bool AnyThisFrame(const VelDepths& set) {
    for (const VelDepth& v : set)
        if (v.frame == g_frame) return true;
    return false;
}
// A focus image takes outer's G-buffer only in frames whose forward pass also comes from outer: focus's own forward
// geometry differs from outer's by float rounding far from the origin (up to about a millimetre), so its own forward pass
// over outer's G-buffer shows the cockpit twice under DLAA or the game's TAA. When outer's live forward pass of the eye
// was refused or failed in this frame (or is off), the focus group's first G-buffer task takes back the skip and the
// group draws its own G-buffer, SSAO, lights and forward pass.
bool g_gbufWithFwd = true;  // [debug] mvr_gbuffer_with_forward (restart only)
uint64_t g_fwdDone[2] = {};  // the frame in which outer's live forward pass of the eye ended or was refused
bool g_gbufEarlyLogged[2] = {};  // a focus G-buffer task ran before that (logged once per eye)
// Mode 3 in the corner layout (B20): outer's forward depth goes back into outer's clone as view 0 drew it through M_0
// (exact, for the crowd, K4), so outer's velocity pass (outer's own geometry, LESS_EQUAL) would miss it where M_0 rounds
// nearer, as focus's did in mode 0: those pixels keep the camera motion of their linear depth (hundreds of pixels on the
// cockpit while driving), which DLSS and B10 take (the night artefacts of 2026-11-17, docs/dlaa-plan.md). Outer's
// velocity pass gets this conservative copy instead (OuterVelocityDsv), as focus's gets g_vel. The outer groups run one
// after the other, so one set of copies serves both eyes.
VelDepths g_velOut;
// The same of outer R's own depth when outer L's forward pass drew it (the four views): its velocity pass draws with the
// engine's own matrices, which round differently.
VelDepths g_velRight;
bool g_velOutLogged = false;
int g_curFocus = -1;  // the focus group whose clones are in (FocusGroupIn)
bool g_four_rightIn = false;  // outer R's group runs on its own copies (OuterRBegin)
uintptr_t g_phase3BuildVt = 0;  // focus's CPhase3BuildCommandThread (quad, by class name)
uint64_t g_fwdOk[2] = {};       // the frame whose forward pass of the eye put view 1 into focus's clones
bool g_liveFaultOff = false;    // the live forward pass off after faults at its end (LiveFault)
// O3 (mvr_pass.h SetForwardTransparent): outer's CForwardRender draws focus's transparent objects as view 1.
uintptr_t g_fwdRenderVt = 0;  // CForwardRender (quad, by class name)
int g_fwdT = 2;               // [debug] mvr_forward_transparent (live)
uint64_t g_fwdTOk[2] = {};    // the frame whose CForwardRender of the eye put view 1 into focus's clones
// The eye's CPhase3Render forward color and depth (the live pass's own copies' originals, only compared) and its frame.
ID3D11Resource* g_fwdPair[2][2] = {};
uint64_t g_fwdPairFrame[2] = {};
struct FwdTStats {
    unsigned long long passes[2] = {}, ok[2] = {}, draws = 0, lowRes = 0, focusEmptied[2] = {}, cullSkipped[2] = {};
    unsigned long long native = 0, slices = 0, copyIns = 0, clearFills = 0, copiedBack = 0;  // the passes that ran
    unsigned long long kept = 0, backSkips = 0, outSkips = 0, depthWritten = 0, dsChecks = 0;  // mode 2
    // Late objects: the queue's kept for focus, and draws per CForwardRender of the O3 frames, by [low-resolution
    // objects in outer's]: outer's and focus's into the forward color after the first segment and into the
    // low-resolution target, focus's in the first segment.
    unsigned long long lateKept = 0, lateLow = 0;
    struct Late {
        unsigned long long outer = 0, focus = 0, outerColor = 0, outerHalf = 0, first = 0, color = 0, half = 0;
    } late[2];
    // CPostForwardBlurRender in O3 frames, by eye: frames, outer's draws, focus's.
    unsigned long long blurFrames[2] = {}, blurOuter[2] = {}, blurFocus[2] = {};
    double ms[2] = {};
    std::vector<Reason> reasons;
};
FwdTStats g_ts, g_ttot;
bool g_fwdTLate = true;         // [debug] mvr_forward_transparent_late (live)
bool g_fwdTLow[2] = {};         // the eye's CForwardRender with O3 had low-resolution objects (latest)
// Focus's CForwardRender of an O3 frame: its draws by target (FwdTStats::Late).
struct FocusForward {
    uint8_t* task = nullptr;  // null: none runs
    int eye = 0;
    int seg = 0;                      // 0 before the forward color's first bind, 1 on it, 2 after it
    bool onColor = false, onHalf = false;
    unsigned first = 0, late = 0, half = 0;
} g_ff;

// The draws of the eye groups' CPostForwardBlurRender. Focus's is recorded from the queue O3 cuts down for its
// CForwardRender (quad, QueueBack), and focus culling is off in these frames, so it draws what outer's draws.
struct BlurPass {
    uint8_t* task = nullptr;  // null: none runs
    int group = 0;
    unsigned draws = 0;
} g_blur;
uintptr_t g_blurVt = 0;           // CPostForwardBlurRender (quad, by class name)
unsigned g_blurOuter[2] = {};     // outer's draws, in the frame below
uint64_t g_blurFrame[2] = {};
constexpr unsigned kBlurFewFrames = 10;
unsigned g_blurFew[2] = {};       // frames in a row with clearly fewer draws in focus
bool g_blurWarned = false;

// O3 with mvr_forward_transparent 2: the copies of the eye's forward color and depth as CPhase3Render's live pass left
// them (slice 0 = the game's texture, slice 1 = focus's clone), from that pass's end while nothing writes them, their
// game textures or focus's clones: outer's CForwardRender then starts its MVR part without copying them in. Writes seen:
// a draw while one is bound as a target (a depth only when the draw's depth-stencil state writes), a clear, a copy, any
// other MVR pass; a write ends the slice it reaches.
struct KeepT {
    ID3D11Resource* orig = nullptr;  // the game's texture (compared only)
    ID3D11Resource* arr = nullptr;   // the copy (native: orig itself)
    ID3D11Resource* clone = nullptr;
    bool native = false;
    bool keep0 = false, keep1 = false;
    UINT base = 0;  // Copy::base
};
struct FwdKeep {
    bool armed = false;
    bool family = false;  // Copy::family of the copies
    int eye = -1;
    uint64_t frame = 0;
    KeepT t[2];  // color, depth
    // Bits 2k (slice 0) and 2k + 1 (slice 1) of t[k] that the bound targets write on a draw (the depth's only when the
    // draw's state writes).
    unsigned colorMask = 0, depthMask = 0;
};
FwdKeep g_keep;
enum KeepLoss { KeepLostDraw, KeepLostClear, KeepLostCopy, KeepLostPass, kKeepLosses };
const char* const kKeepLoss[kKeepLosses] = {"draw", "clear", "copy", "another pass"};
struct KeepStats {
    unsigned long long armed = 0, used = 0, lost[kKeepLosses] = {}, dsWrites = 0;
};
KeepStats g_ks, g_kstot;
std::atomic<uint64_t> g_buildRan[2] = {};  // the frame in which focus's CPhase3BuildCommandThread ran (then its
                                            // CPhase3Render runs too: the pair records and replays its buffers)
// B19 (mvr_pass.h): focus's own live track map skipped.
uintptr_t g_ltRenderVt = 0, g_ltBuildVt = 0;  // CLiveTrackRender, CLiveTrackBuildCommandThread (quad, by class name)
bool g_ltOn = true;          // [debug] mvr_livetrack_skip and its hotkey
bool g_ltStopped = false;    // a draw in a focus group without its map read the map
bool g_ltMapFrame = false;   // quad: a task map frame
uint64_t g_ltBuildSkip[2] = {};  // the frame in which focus's CLiveTrackBuildCommandThread was skipped
std::atomic<int> g_ltWatch{-1};  // the focus group (eye) running now without its map: its draws are checked
ID3D11PixelShader* g_ltLastPs = nullptr;  // only compared (the latest draw's PS and whether it reads the map)
bool g_ltLastReads = false;
struct LtStats {
    uint64_t skipped[2] = {}, builds[2] = {}, ran[2] = {}, checked = 0, reads = 0;
    std::vector<Reason> reasons;
    // Focus's early map (quad's EarlyMap) per eye: runs, their CPU, engine faults, why not run; the passes
    // whose view 1 read it, those that read outer's window, why they did not get it after a run.
    uint64_t earlyRuns[2] = {}, earlyFaults = 0, earlyUsed[2] = {}, windowUsed[2] = {};
    double earlyMs[2] = {};
    std::vector<Reason> earlyReasons, earlyMissed;
    // Outer's CLiveTrackRender with MVR (mvr_livetrack_mvr): passes, those whose view 1 went into focus's clones
    // (the early run then skipped), their CPU, draws, targets on the game's three-slice arrays, copies (in, cleared
    // first, back), depths not copied out, passes with outer's jitter in view 1, draws by PS kind (patched, plain); why
    // not with MVR.
    uint64_t mvrPasses[2] = {}, mvrOk[2] = {}, mvrDraws = 0, mvrCopyIns = 0, mvrClearFills = 0, mvrCopiedBack = 0;
    uint64_t mvrSlices = 0, mvrDepths = 0, mvrJitterUnknown = 0, mvrPsPatched = 0, mvrPlain = 0;
    // The eye's G-buffer pass after its live track pass: view 1's jitter the same, different (the largest difference).
    uint64_t jitSame[2] = {}, jitDiff[2] = {};
    float jitMax = 0;
    double mvrMs[2] = {};
    std::vector<Reason> mvrReasons;
};
LtStats g_lts, g_ltot;
std::string g_ltLastWhy;  // the smoke's
bool g_track = false;           // an early run: the focus clones its tasks bind or clear are noted
// The engine textures whose focus clones the early runs or the forward passes write (only compared). Focus L and R
// share the focus clones, and outer R's group writes focus R's results before focus L's group reads focus L's: each
// of these clones needs focus R's own copy (a twin, clones::WantTwin) before focus R's work goes into outer R's group.
constexpr size_t kMaxTwins = 48;
std::vector<ID3D11Resource*> g_twinOrigs;
// A clear of a target of another size in the live forward pass (repeated on its focus clone at the end).
struct OtherClear {
    ID3D11Resource* orig = nullptr;  // only compared
    ID3D11Resource* res = nullptr;   // the texture as cleared (only compared with Copy::orig)
    bool depth = false;
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
    float col[4] = {};
    UINT flags = 0;
    float d = 0;
    UINT8 s = 0;
};
std::vector<OtherClear> g_otherClears;
// The module's views on focus's clones (the forward pass's depth target, the repeated clears).
struct CloneView {
    ID3D11Resource* tex = nullptr;  // only compared (the view holds a reference)
    int kind = 0;                   // 0 RTV, 1 DSV, 2 SRV (B12)
    uint8_t desc[32] = {};
    ComPtr<ID3D11View> v;
};
std::vector<CloneView> g_cloneViews;
// Cleared at a frame start above the first number: a pass keeps views it got.
constexpr size_t kCloneViewsMax = 256, kCloneViewsHard = 1024;
// The live forward pass per stats interval and for the session (in Stats would make it longer still).
struct FwdStats {
    uint64_t passes[2] = {}, ok[2] = {}, skipped[2] = {}, buildSkipped[2] = {}, own[2] = {};
    uint64_t draws = 0, otherClears = 0, otherClearMisses = 0;
    uint64_t velBinds = 0;  // mode 3: velocity pass binds given the conservative depth
    uint64_t outerVelCopies = 0, outerVelBinds = 0;  // mode 3 in the corner layout: outer's (g_velOut)
    // B11: velocity passes that got outer's vectors and skipped their draws, passes that drew (with reasons).
    uint64_t velFilled[2] = {}, velDrawn[2] = {}, velSkippedDraws = 0;
    std::vector<Reason> velReasons;
    uint64_t liveTracks = 0, liveTrackFails = 0;  // live track maps read in the focus window for view 1
    uint64_t copyIns = 0, clearFills = 0, msTargets = 0, colorSkips = 0;  // B12 (Pass)
    uint64_t sliceTargets[2] = {}, sliceClears = 0;  // B12 step 5 (Pass), per eye
    uint64_t focusDepthClears = 0;  // MSAA depth initialized without an in-pass clear
    // Targets of another size drawn with two views (Pass::other): passes per eye, draws, targets into focus's clones.
    uint64_t otherPasses[2] = {}, otherDraws = 0, otherTargets = 0;
    double ms[2] = {};
    std::vector<Reason> reasons;
};
FwdStats g_fs, g_ftot;
// Reasons already in the log: each once, also when several take turns from frame to frame.
struct LoggedReasons {
    std::vector<std::string> seen;
    bool First(const std::string& why) {
        if (seen.size() >= 32 || std::find(seen.begin(), seen.end(), why) != seen.end()) return false;
        seen.push_back(why);
        return true;
    }
};
LoggedReasons g_fwdFails;
struct TestLive {
    unsigned passes = 0, ok = 0, focusSkipped = 0, buildSkipped = 0, otherClears = 0, otherClearMisses = 0;
    unsigned velBinds = 0, velFilled = 0, velSkippedDraws = 0, velDrawn = 0;
    unsigned native = 0, copiedBack = 0;  // B17: the last live pass's targets that were the game's arrays, copied back
    unsigned copyIns = 0, clearFills = 0, msTargets = 0, colorSkips = 0;  // B12: the last live pass's
    unsigned sliceTargets = 0, sliceClears = 0;                           // B12 step 5: the last live pass's
    unsigned focusDepthClears = 0;
    unsigned otherDraws = 0, otherTargets = 0;  // the last live pass's (Pass::other)
    unsigned composites = 0;
    std::string why;
    unsigned transparentPasses = 0, transparentOk = 0;  // O3
    unsigned transparentKept = 0, transparentBackSkips = 0, transparentOutSkips = 0;  // O3, the last pass
    bool transparentDepthWritten = false;
    unsigned focusFirst = 0, focusLate = 0, focusHalf = 0;  // focus's CForwardRender after O3: draws by target
};
TestLive g_testLive;
// Outer's live track passes with MVR (smoke): passes, those that wrote focus's clones, the last one's counters.
TestLtState g_testLt;
LoggedReasons g_ltFails;
// B11 (mvr_pass.h): the focus velocity pass of the frame per eye, and the eye whose velocity pass is bound now.
enum VelState { VelUndecided, VelFilled, VelDraws };
struct VelSkip {
    uint64_t frame = 0;
    VelState state = VelUndecided;
};
VelSkip g_velSkip[2];
std::atomic<int> g_velBound{-1};
bool g_velSkipOn = true;  // [debug] mvr_velocity_skip and its hotkey
VelocityFillFn g_velFill = nullptr;
bool g_gbufPsOn = true;  // B13: [debug] mvr_gbuffer_ps and its hotkey
bool g_directOn = true;  // B15: [debug] mvr_direct_extract and its hotkey
// B17: [debug] mvr_native_targets and its hotkey; the smoke's stand-ins for clones::IsArray and clones::WantArray.
bool g_nativeOn = true;
uint32_t g_cloneGen = 0;  // clones::Generation() last seen
NativeFn g_nativeFn = nullptr;
WantArrayFn g_wantFn = nullptr;
bool IsNative(ID3D11Resource* r) { return g_nativeFn ? g_nativeFn(r) : clones::IsArray(r); }
void WantNative(ID3D11Resource* r, UINT slices, bool outerSlice = false) {
    if (g_wantFn)
        g_wantFn(r, slices, outerSlice);
    else if (!g_cloneFn)
        clones::WantArray(r, slices, outerSlice);
}
// B20 K5b with DLSS SR: the engine texture's focus scene clone as a three-slice array (clones::WantSceneSlices; the
// smoke's stand-in).
WantSceneFn g_wantSceneFn = nullptr;
void WantScene(ID3D11Resource* e) {
    if (g_wantSceneFn)
        g_wantSceneFn(e);
    else if (!g_cloneFn)
        clones::WantSceneSlices(e);
}
// B20 K5: a multisampled forward target in the corner layout that is outer's own clone (outer's size): its engine
// texture becomes a three-slice array at the next frame start, outer's clone its slice 0 (the corner), focus's clones
// its slices 1 and 2 (clones::WantArray with outerSlice). Then the pass copies nothing in or out (as B12 step 5).
bool WantCornerMs(ID3D11Resource* r) {
    if (!r || !g_nativeOn || !g_msSlices) return false;
    bool ok = false;
    const D3D11_TEXTURE2D_DESC d = DescOf(r, &ok);
    const Sizes cur = Cur();
    if (!ok || d.SampleDesc.Count == 1 || d.ArraySize != 1 || d.MipLevels != 1 || d.Width != cur.ow ||
        d.Height != cur.oh)
        return false;
    ID3D11Resource* e = EngineOf(r);
    if (!e || e == r) return false;
    WantNative(e, 3, true);
    return true;
}
void WantCornerMs(UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    auto want = [](ID3D11View* v) {
        if (!v) return;
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        WantCornerMs(r.Get());
    };
    for (UINT i = 0; i < n && rtv; ++i) want(rtv[i]);
    want(dsv);
}
// B20 K5b (mvr_gbuffer_slices): the corner layout without DLSS SR, focus at the game's size. The G-buffer pass's colors
// (outer's clones bound) ask for their engine textures as three-slice arrays at the game's size (clones::WantArray:
// slice 0 the engine's views, focus L's clone slice 1, focus R's twin slice 2; outer's clone stays a texture of its
// own); the pass then draws view 1 into focus's slice (no extract copy). Its other copies (the depth: focus gets it
// conservative; and the forward pass's, which bind that depth) get three slices too, so outer R draws view 1 into slice
// 2 of all its targets (renderTargetIndexOffset is one per pass).
// With DLSS SR (focus's targets its scene clones, smaller than the game's size) the same with focus's scene clones: they
// become three-slice arrays of ours (clones::WantSceneSlices: focus L slice 1, focus R's twin slice 2, slice 0 the pass's
// scratch), when focus's render size is not smaller than outer's in either axis (the slices are then the scene clones'
// size). With DLSS SR on outer alone (focus at the game's size) as without SR.
bool ScenePath() { return SrScene() && !FocusAtGame(); }
bool GbufSlices() {
    if (!g_gbufSlices) return false;
    if (!ScenePath()) return FocusAtGame();
    const Sizes s = Cur();
    return s.fw >= s.ow && s.fh >= s.oh;
}
// The array behind outer's clone `res` (described by d) that is focus's target when it is a three-slice array of
// aw x ah whose focus clone is its slice 1: the engine's (the clones module's B17 array) or, with DLSS SR, focus's scene
// clone of ours. Else null. Not referenced (the engine or the clones module holds it).
ID3D11Texture2D* FocusSliceArray(ID3D11Resource* res, const D3D11_TEXTURE2D_DESC& d, UINT aw, UINT ah) {
    if ((d.BindFlags & D3D11_BIND_DEPTH_STENCIL) || d.SampleDesc.Count != 1 || d.MipLevels != 1) return nullptr;
    ID3D11Resource* e = EngineOf(res);
    if (!e || e == res || FocusSliceOf(res, 0, nullptr, nullptr) != 1) return nullptr;
    ID3D11Texture2D* t = FocusTarget(res);
    if (!t || ((ID3D11Resource*)t == e ? !IsNative(e) : !ScenePath())) return nullptr;
    const D3D11_TEXTURE2D_DESC ad = DescOf(t);
    if (ad.ArraySize < 3 || ad.Width != aw || ad.Height != ah || ad.MipLevels != 1 || ad.Format != d.Format ||
        ad.SampleDesc.Count != 1)
        return nullptr;
    return t;
}

// Jitter diagnosis (B9c run 2: view 1 about 0.27 px off focus's own forward pass in x, the sign changing between
// frames): in a forward test shot frame the game's camera constants at the first draw of each eye group's
// CPhase1Render and CPhase3Render: VS slot 12 (COMMON_BUFFER2, capture B2): projMatrix at byte 128,
// screenSpaceDimensions 384, viewportPixelDimensions 464, cameraJitter 944 (61 registers).
constexpr UINT kCamSlot = 12, kCamBytes = 976, kCamProj = 128, kCamSsd = 384, kCamVpd = 464, kCamJitter = 944;
struct Probe {
    bool on = false, done = false;
    int group = -1;
    uint8_t* task = nullptr;
    const char* name = "";
};
Probe g_probe;
const char* const kGroupName[4] = {"outer L", "outer R", "focus L", "focus R"};

// B20 K5a diagnosis: in a shot frame (mvr_shot_compare=0) the slices of outer L's multisampled forward color, resolved
// right after its live pass (slice 0 outer's corner, 1 focus L, 2 focus R from the last frame).
constexpr int kSliceShots = 3;
struct SliceShot {
    bool armed = false;
    int base = -1;
    uint64_t frame = 0;
    ComPtr<ID3D11Texture2D> tex[kSliceShots];
};
SliceShot g_sliceShot;
char g_sliceShotNames[kSliceShots][32] = {};

void FwdRefused(const char* why) {
    if (g_fshot.armed && g_fshot.why.empty() && why) g_fshot.why = why;
}

// Test (smoke) snapshot of the latest pass.
TestState g_test;

// VS slot 3 of the pass (FillM, SetRows; by instancing also a change of view 1's slice).
void UploadRows(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    Internal in;
    if (!p.inst) {
        c->UpdateSubresource(g_g.rowsCb.Get(), 0, nullptr, p.rows, 0, 0);
        return;
    }
    const float* w = p.window;
    float r[mvrvs::kCbRows][4] = {{w[0], 0, 0, w[1]}, {0, w[2], 0, w[3]}, {0, 0, 1, 0}, {0, 0, 0, 1}};
    const uint32_t key[2] = {dxbc::kMvrVsMagic, p.viewSlice};
    memcpy(r[mvrvs::kCbInstKeyRow], key, sizeof(key));
    c->UpdateSubresource(g_g.rowsCb.Get(), 0, nullptr, r, 0, 0);
    p.keySlice = p.viewSlice;
}

// NVAPI does not take Direct3D's lock. With the multithread protection on another thread may use the context at the same
// time, and the driver then hangs or crashes.
NvAPI_Status SetViewMode(ID3D11DeviceContext* c, NV_MULTIVIEW_PARAMS* p) {
    ID3D11Multithread* const lock = g_g.lock.Get();
    if (!lock || !lock->GetMultithreadProtected()) return NvAPI_D3D_SetMultiViewMode(c, p);
    NvAPI_Status st = NVAPI_ERROR;
    lock->Enter();
    __try {
        st = NvAPI_D3D_SetMultiViewMode(c, p);
    } __finally {
        lock->Leave();
    }
    return st;
}

bool SetViews(ID3D11DeviceContext* c, NvU32 views) {
    if (g_p.inst) {  // the draws double their instances (DrawViews); a single instance is view 0 anyway
        if (views > 1 && g_p.mFilled && g_p.keySlice != g_p.viewSlice) UploadRows(c);
        return true;
    }
    NV_MULTIVIEW_PARAMS p = {};
    p.version = NV_MULTIVIEW_PARAMS_VER;
    p.numViews = views;
    for (NvU32 i = 0; i < 4; ++i) p.renderTargetIndexOffset[i] = i;
    p.renderTargetIndexOffset[1] = g_p.viewSlice;  // B12 step 5: 2 in outer R's pass on three-slice arrays
    NvAPI_Status st;
    {
        hookprof::SubScope prof(hookprof::SSetViews);
        st = SetViewMode(c, &p);
    }
    if (st == NVAPI_OK) return true;
    if (!g_p.viewsFailures++ && !g_st.viewsFailures)
        Log("MVR G-buffer: NvAPI_D3D_SetMultiViewMode(%u views) %s", (unsigned)views, NvErr(st).c_str());
    return false;
}

void ReleasePassRefs(Pass& p) {
    if (p.slot3) p.slot3->Release();
    p.slot3 = nullptr;
    if (p.psSlot3) p.psSlot3->Release();
    p.psSlot3 = nullptr;
}

void ResetLiveTrack();
void ResetMsScratch();

void ReleaseAll() {
    ReleasePassRefs(g_p);
    g_p = Pass{};
    g_copies.clear();
    g_views.clear();
    for (Stash& s : g_stash) s = Stash{};
    g_shot = Shot{};
    g_fshot = FwdShot{};
    for (StashG& g : g_fwd) g = StashG{};
    g_fwdN = 0;
    g_fwdDepthIn.Reset();
    for (auto& t : g_fourDepthIn) t.Reset();
    g_fwdDepthIn0.Reset();
    g_fwdDepthInOther.Reset();
    ResetMsScratch();
    g_srvClones.clear();
    g_twinOrigs.clear();
    g_otherClears.clear();
    g_cloneViews.clear();
    for (VelDepths& set : g_vel)
        for (VelDepth& v : set) v = VelDepth{};
    for (VelDepth& v : g_velOut) v = VelDepth{};
    for (VelDepth& v : g_velRight) v = VelDepth{};
    ResetLiveTrack();
    FourRelease();
    g_g = Gpu{};
}

// Render thread, in a pass: a draw or VS set with a shader on MVR's slots (mvrvs::SlotClash, mvrps::Info::slotClash).
// The pass in progress finishes; from the next frame start the focus groups run their own pass.
void SlotClash(const char* what, const char* sum) {
    ++g_slotDraws;
    if (g_slotOff) return;
    g_slotOff = true;
    Log("MVR G-buffer: WARNING: the game's %s%s%s uses a slot MVR binds (VS and PS constant buffer %u, PS t%u..t%u) and "
        "drew in an MVR pass (frame %llu); MVR off for this session (the focus groups run their own pass)",
        what, sum && *sum ? " " : "", sum ? sum : "", mvrvs::kCbSlot, mvrps::kTexBase,
        mvrps::kTexBase + mvrps::kTextures - 1, (unsigned long long)g_frame);
}

void Fail(const char* where, unsigned long code) {
    const char* step = t_step;
    t_step = nullptr;
    g_on = false;
    if (t_pass && Imm()) SetViews(Imm(), 1);
    if (t_pass && Imm() && g_p.inst)  // the key must not meet the game's own instanced draws
        Guard([] {
            t_internal = true;
            ID3D11Buffer* none = nullptr;
            Imm()->VSSetConstantBuffers(mvrvs::kCbSlot, 1, &none);
        });
    if (t_pass) samplers::EndFocusPart(Imm());
    t_pass = false;
    t_internal = false;
    g_test.faulted = true;
    if (g_dead.exchange(true)) return;
    Log("MVR G-buffer: ERROR: exception 0x%08lX in %s%s%s; off for this session (the focus groups run their own pass)",
        code, where, step ? ", at " : "", step ? step : "");
}

// ---------------------------------------------------------------- copies and views

// An entry of g_copies that nothing uses now, -1: none (there may be room for a new one).
int FreeCopy() {
    for (int k = 0; k < (int)g_copies.size(); ++k)
        if (!g_copies[k].arr) return k;  // released at a frame start
    if ((int)g_copies.size() >= kMaxCopies)
        for (int k = 0; k < (int)g_copies.size(); ++k)
            if (g_copies[k].lastFrame + 2 < g_frame) return k;
    return -1;
}

// The texture and views of `cp` (its fields say what it is a copy of), kept in entry `slot` (-1: a new one). fsArr: focus's
// array to draw into; corner: smaller than the slices. -1: not made.
int MakeCopy(ID3D11DeviceContext* c, Copy&& cp, ID3D11Resource* res, ID3D11Texture2D* fsArr, bool corner, int slot) {
    DXGI_FORMAT dsvF, srvF;
    const D3D11_TEXTURE2D_DESC& d = cp.desc;
    DepthFormats(d.Format, dsvF, srvF);
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    if (!dev) return -1;
    if (cp.native) {
        if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&cp.arr))) return -1;
        if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE)) srvF = DXGI_FORMAT_UNKNOWN;  // no depth view: no stash
    } else if (fsArr) {
        cp.arr = fsArr;  // B20 K5b: the engine's array (a color: no depth view)
    } else {
        D3D11_TEXTURE2D_DESC a = d;
        a.ArraySize = cp.slices;
        a.Width = cp.aw;
        a.Height = cp.ah;
        a.MiscFlags &= ~(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
                         D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_GDI_COMPATIBLE |
                         D3D11_RESOURCE_MISC_TEXTURECUBE);
        if (cp.depth && srvF != DXGI_FORMAT_UNKNOWN) a.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&a, nullptr, &cp.arr))) return -1;
    }
    if (corner && cp.depth && dsvF != DXGI_FORMAT_UNKNOWN) {  // B20 K2: slice 0's corner goes back by a depth pass
        D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = dsvF;
        dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        dev->CreateDepthStencilView(res, &dv, &cp.backDsv);
    }
    if (cp.depth && srvF != DXGI_FORMAT_UNKNOWN) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = srvF;
        if (d.SampleDesc.Count > 1) {
            sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
            sv.Texture2DMSArray = {0, cp.slices};
        } else {
            sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            sv.Texture2DArray = {0, 1, 0, cp.slices};
        }
        dev->CreateShaderResourceView(cp.arr.Get(), &sv, &cp.depthSrv);
    }
    cp.used = true;
    cp.lastFrame = g_frame;
    if (slot >= 0) {
        DropViewsOf(slot);
        g_copies[slot] = std::move(cp);
        return slot;
    }
    g_copies.push_back(std::move(cp));
    return (int)g_copies.size() - 1;
}

int FourCopyFor(ID3D11DeviceContext* c, ID3D11Resource* res, const D3D11_TEXTURE2D_DESC& d, bool isArray);  // below
int CopyFor(ID3D11DeviceContext* c, ID3D11Resource* res) {
    bool ok = false;
    const D3D11_TEXTURE2D_DESC d = DescOf(res, &ok);
    if (!ok) return -1;
    // B17: the game's own two-slice array (clones.h) is the copy itself unless mvr_native_targets is off (then a copy
    // like before, with slice 0 copied in and back: the A/B of the copies' cost).
    const bool isArray = d.ArraySize >= 2 && d.ArraySize <= 4 && IsNative(res);  // B12 step 5: three slices
    if (d.ArraySize != 1 && !isArray) return -1;
    if (t_pass && g_p.family) return FourCopyFor(c, res, d, isArray);
    const bool native = isArray && g_nativeOn;
    // B20 K2: in the corner layout an outer-size target (outer's clone) gets a copy at the slices' size, a target of
    // another size that qualified (OtherWhy) one at the slices' same share.
    const bool cornerMain = t_pass && g_p.corner && !isArray && d.Width == g_p.w && d.Height == g_p.h;
    const bool cornerOther = t_pass && g_p.corner && !isArray && g_p.otherAw && d.Width == g_p.otherTw &&
                             d.Height == g_p.otherTh;
    const bool corner = cornerMain || cornerOther;
    const UINT aw = cornerMain ? g_p.sw : cornerOther ? g_p.otherAw : d.Width;
    const UINT ah = cornerMain ? g_p.sh : cornerOther ? g_p.otherAh : d.Height;
    // B20 K5: D3D11 copies no part of a multisampled texture, so outer's multisampled clone has no copy in the corner
    // layout (the mapping fails, the rest of the pass runs plain); its engine texture becomes an outer slice array.
    if (corner && d.SampleDesc.Count > 1) {
        if (g_p.forward) WantCornerMs(res);
        return -1;
    }
    // B20 K5b: three slices in the corner layout; a G-buffer color whose engine texture is focus's slice array draws
    // into that array, one that is not yet asks for it (made at the next frame start).
    const bool three = cornerMain && GbufSlices();
    ID3D11Texture2D* const fsArr = three && g_nativeOn ? FocusSliceArray(res, d, aw, ah) : nullptr;
    // An array of four slices (the four views): this pass draws into the first two, or with focus's clones as slices 1 and
    // 3 into slice 0 and one of them.
    const UINT own = d.ArraySize < 4 ? d.ArraySize : IsScratch(res) ? 2 : 4;
    const UINT slices = native ? own : fsArr ? DescOf(fsArr).ArraySize : three ? 3 : 2;
    if (three && g_nativeOn && !fsArr && t_pass && !g_p.forward && !(d.BindFlags & D3D11_BIND_DEPTH_STENCIL) &&
        d.SampleDesc.Count == 1 && d.MipLevels == 1)
        if (ID3D11Resource* e = EngineOf(res); e && e != res) {
            if (!ScenePath()) {
                if (!IsNative(e)) WantNative(e, 3);
            } else if (ID3D11Texture2D* ft = FocusTarget(res);  // DLSS SR: focus's scene clone, not yet an array
                       ft && (ID3D11Resource*)ft != e && FocusSliceOf(res, 0, nullptr, nullptr) == 0) {
                WantScene(e);
            }
        }
    int slot = -1;
    for (int k = 0; k < (int)g_copies.size(); ++k) {
        Copy& cp = g_copies[k];
        if (cp.orig != res || cp.family) continue;
        if (SameLayout(cp.desc, d) && cp.native == native && cp.aw == aw && cp.ah == ah && cp.slices == slices &&
            cp.fslice == (fsArr != nullptr) && (!fsArr || cp.arr.Get() == fsArr)) {
            cp.used = true;
            cp.lastFrame = g_frame;
            if (isArray && cp.lastSeen != g_frame) {  // B20 K5: outer's slice clone made after the copy
                const D3D11_TEXTURE2D_DESC seen = SeenDescOf(res);
                cp.tw = seen.Width;
                cp.th = seen.Height;
                cp.lastSeen = g_frame;
            }
            return k;
        }
        slot = k;  // a new texture at the address of a released one (or the other B17 mode)
        break;
    }
    if (slot < 0) slot = FreeCopy();
    if (slot < 0 && (int)g_copies.size() >= kMaxCopies) return -1;
    // The G-buffer's targets at the outer size become the game's own arrays at the next frame start (B17), and so do
    // the forward pass's multisampled ones (B12: a copy of slice 0 in and back is 8 times the data with MSAA 8x; the
    // single-sample forward color stays a copy, DLAA's inputs would need a copy of an array).
    // B12 step 5 (mvr_ms_slices): the multisampled ones with three slices (focus R's view 1 in slice 2).
    // Outer's live track pass with focus's map at the game's size: its single-sample targets with three slices, focus's
    // clones of them slices 1 and 2 (nothing copied in, back or into focus's map).
    const bool ltSlices = g_p.lt && g_p.fw == g_p.w && g_p.fh == g_p.h;
    if (!isArray && !corner && g_nativeOn && t_pass && d.Width == g_p.w && d.Height == g_p.h && d.MipLevels == 1 &&
        (g_p.lt ? ltSlices && d.SampleDesc.Count == 1
                : g_p.forward ? d.SampleDesc.Count > 1 : d.SampleDesc.Count == 1))
        WantNative(res, g_p.lt || (g_p.forward && g_msSlices) ? 3 : 2);
    Copy cp;
    cp.orig = res;
    cp.desc = d;
    const D3D11_TEXTURE2D_DESC seen = isArray ? SeenDescOf(res) : d;  // B20 K5: outer's corner of a slice array
    cp.tw = seen.Width;
    cp.th = seen.Height;
    cp.lastSeen = g_frame;
    cp.depth = (d.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
    cp.native = native;
    cp.fslice = fsArr != nullptr;
    cp.slices = slices;
    cp.aw = aw;
    cp.ah = ah;
    return MakeCopy(c, std::move(cp), res, fsArr, corner, slot);
}

// The copy's view for a view of the game (checked against its resource: views are released and made again); a view
// of a copy itself (the pass read the bound views back) stays.
ID3D11View* FindView(void* v, int* copy = nullptr) {
    for (size_t i = 0; i < g_views.size(); ++i) {
        ViewMap& m = g_views[i];
        if (m.arr.Get() == v) {
            if (copy) *copy = m.copy;
            return m.arr.Get();
        }
        if (m.orig != v || m.family != g_p.family) continue;
        ComPtr<ID3D11Resource> res;
        static_cast<ID3D11View*>(v)->GetResource(&res);
        if (m.copy >= 0 && m.copy < (int)g_copies.size() && res.Get() == g_copies[m.copy].orig &&
            SameLayout(DescOf(res.Get()), g_copies[m.copy].desc)) {
            g_copies[m.copy].used = true;
            g_copies[m.copy].lastFrame = g_frame;
            if (copy) *copy = m.copy;
            return m.arr.Get();
        }
        g_views.erase(g_views.begin() + i);
        return nullptr;
    }
    return nullptr;
}

void AddView(void* v, int k, ID3D11View* arr) {
    if (g_views.size() >= kMaxViews)
        g_views.erase(std::remove_if(g_views.begin(), g_views.end(),
                                     [](const ViewMap& m) {
                                         return m.copy < 0 || m.copy >= (int)g_copies.size() ||
                                                g_copies[m.copy].lastFrame < g_frame;
                                     }),
                      g_views.end());
    ViewMap m;
    m.orig = v;
    m.copy = k;
    m.arr = arr;
    m.family = k >= 0 && k < (int)g_copies.size() && g_copies[k].family;
    g_views.push_back(std::move(m));
}

// Outer R's own slice of an array of the game (its views in outer R's group): described as a view of a single texture.
void OwnSliceDesc(D3D11_RENDER_TARGET_VIEW_DESC& d) {
    if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY) d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
    if (d.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2DARRAY) return;
    const UINT mip = d.Texture2DArray.MipSlice;
    d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    d.Texture2DArray = {};
    d.Texture2D.MipSlice = mip;
}
void OwnSliceDesc(D3D11_DEPTH_STENCIL_VIEW_DESC& d) {
    if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY) d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
    if (d.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2DARRAY) return;
    const UINT mip = d.Texture2DArray.MipSlice;
    d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    d.Texture2DArray = {};
    d.Texture2D.MipSlice = mip;
}

// The copy's view on both slices for a view of the game, or null (counted).
ID3D11RenderTargetView* ArrayRtv(ID3D11DeviceContext* c, ID3D11RenderTargetView* v) {
    if (ID3D11View* m = FindView(v)) return static_cast<ID3D11RenderTargetView*>(m);
    ComPtr<ID3D11Resource> res;
    v->GetResource(&res);
    const int k = CopyFor(c, res.Get());
    D3D11_RENDER_TARGET_VIEW_DESC d{};
    v->GetDesc(&d);
    bool ok = k >= 0;
    const UINT base = ok ? g_copies[k].base : 0, slices = ok && !base ? g_copies[k].slices : 2;
    if (base) OwnSliceDesc(d);
    if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D) {
        const UINT mip = d.Texture2D.MipSlice;
        d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray = {mip, base, slices};
    } else if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMS) {
        d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
        d.Texture2DMSArray = {base, slices};
    } else {
        ok = false;
    }
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    ComPtr<ID3D11RenderTargetView> out;
    if (!ok || !dev || FAILED(dev->CreateRenderTargetView(g_copies[k].arr.Get(), &d, &out))) {
        ++g_p.mapFailures;
        return nullptr;
    }
    AddView(v, k, out.Get());
    return out.Get();
}

ID3D11DepthStencilView* ArrayDsv(ID3D11DeviceContext* c, ID3D11DepthStencilView* v) {
    if (ID3D11View* m = FindView(v)) return static_cast<ID3D11DepthStencilView*>(m);
    ComPtr<ID3D11Resource> res;
    v->GetResource(&res);
    const int k = CopyFor(c, res.Get());
    D3D11_DEPTH_STENCIL_VIEW_DESC d{};
    v->GetDesc(&d);
    bool ok = k >= 0;
    const UINT base = ok ? g_copies[k].base : 0, slices = ok && !base ? g_copies[k].slices : 2;
    if (base) OwnSliceDesc(d);
    if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D) {
        const UINT mip = d.Texture2D.MipSlice;
        d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray = {mip, base, slices};
    } else if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMS) {
        d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
        d.Texture2DMSArray = {base, slices};
    } else {
        ok = false;
    }
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    ComPtr<ID3D11DepthStencilView> out;
    if (!ok || !dev || FAILED(dev->CreateDepthStencilView(g_copies[k].arr.Get(), &d, &out))) {
        ++g_p.mapFailures;
        return nullptr;
    }
    AddView(v, k, out.Get());
    return out.Get();
}

// The game's view behind a bound view of a copy (null for null; a view that is not a copy's stays).
void* OrigView(ID3D11View* v) {
    if (!v) return nullptr;
    for (const ViewMap& m : g_views)
        if (m.arr.Get() == v) return m.orig;
    return v;
}

// True when the view's texture has the pass's outer size (B20 K5: an outer slice array's corner has it).
bool OuterSize(ID3D11View* v) {
    int k = -1;
    if (FindView(v, &k) && k >= 0) {
        Copy& cp = g_copies[k];
        if (cp.native && cp.slices >= 3 && cp.lastSeen != g_frame) {  // outer's slice clone made after the copy
            const D3D11_TEXTURE2D_DESC seen = SeenDescOf(cp.arr.Get());
            cp.tw = seen.Width;
            cp.th = seen.Height;
            cp.lastSeen = g_frame;
        }
        return cp.tw == g_p.w && cp.th == g_p.h;
    }
    ComPtr<ID3D11Resource> res;
    v->GetResource(&res);
    const D3D11_TEXTURE2D_DESC d = SeenDescOf(res.Get());
    return d.Width == g_p.w && d.Height == g_p.h;
}

// B12 step 5: the slice view 1 of this pass draws into for copy cp: 2 in outer R's live forward pass on a three-slice
// array of the game (the last one of an array of four; slice 1 holds focus L's forward until focus L's group), and (B20 K5b) in outer R's G-buffer pass on
// the corner layout's three-slice copies (slice 1 holds focus L's G-buffer colors), else 1 (the forward pass's own
// three-slice copies in K5b: they are bound with the G-buffer's depth copy). Outer R's live track pass on the game's
// three-slice arrays: 2 as in the live forward pass.
NvU32 SliceFor(const Copy& cp) {
    if (g_p.eye != 1 || cp.slices < 3 || cp.base) return 1;  // from cp.base on
    return cp.family || !g_p.forward || ((g_p.live || g_p.lt) && cp.native) ? cp.slices - 1 : 1;
}
// The slice of cp's array that is focus's clone for the pass's eye (0: a clone of its own; only three-slice arrays).
int FocusSliceOfCopy(const Copy& cp) {
    return (cp.native || cp.fslice) && cp.slices >= 3 && g_p.eye >= 0 ? FocusSliceOf(cp.orig, g_p.eye) : 0;
}

// ---------------------------------------------------------------- B9d: focus clones written, focus R's twins, views

// Bytes per pixel of the formats the eye targets use (4 for the rest; only for the logged size).
double BytesPerPixel(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G8X24_TYPELESS: return 8;
    case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: return 2;
    case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM: return 1;
    default: return 4;
    }
}

void FwdReason(int eye, const char* why) {
    char b[200];
    snprintf(b, sizeof(b), "%s %s", kEye[eye], why);
    AddReason(g_fs.reasons, b);
    AddReason(g_ftot.reasons, b);
}

// A focus clone written by an early run or a forward pass, by its engine texture: it gets focus R's twin.
void NoteOrig(ID3D11Resource* orig) {
    orig = EngineOf(orig);  // B20 K4: outer's clone in the corner layout
    if (!orig || !g_forwardOn) return;  // B8's fills alone need no twins
    for (ID3D11Resource* o : g_twinOrigs)
        if (o == orig) return;
    if (g_twinOrigs.size() >= kMaxTwins) return;
    g_twinOrigs.push_back(orig);
    if (!g_cloneFn) clones::WantTwin(orig);
}

// Every focus clone noted has focus R's twin (asked again for the missing ones; textures without a focus clone any
// more, after a list change, are dropped). Eye L's work notes them, so focus R's early run and forward pass wait one
// frame after a list change. The smoke's fake clones have none.
bool TwinsReady() {
    if (g_cloneFn) return true;
    bool ready = true;
    for (size_t i = 0; i < g_twinOrigs.size();) {
        ID3D11Resource* o = g_twinOrigs[i];
        if (!FocusClone(o)) {  // B20 K4: with DLSS SR its scene clone (an identity clone counts)
            g_twinOrigs.erase(g_twinOrigs.begin() + i);
            continue;
        }
        if (!clones::HasTwin(o)) {
            clones::WantTwin(o);
            ready = false;
        }
        ++i;
    }
    return ready && !g_twinOrigs.empty();
}

// A view bound or cleared during an early run (focus's clones are in): its texture when it is a clone.
void NoteWritten(ID3D11View* v) {
    if (!v || g_cloneFn) return;  // the smoke's fake clones are noted where the module writes them
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    // B20 K4: an identity focus clone is the original itself (clones::IsClone tells it from the engine's own use).
    if (clones::IsClone(r.Get())) NoteOrig((ID3D11Resource*)clones::Original(r.Get()));
}

// The module's RTV (kind 0) or DSV (kind 1) with `desc` on a focus clone (kept; null on failure).
ID3D11View* CloneViewOf(ID3D11Texture2D* t, int kind, const void* desc, size_t n) {
    if (!t || n > sizeof(CloneView::desc)) return nullptr;
    for (const CloneView& e : g_cloneViews)
        if (e.tex == t && e.kind == kind && !memcmp(e.desc, desc, n)) return e.v.Get();
    if (g_cloneViews.size() >= kCloneViewsHard) g_cloneViews.clear();
    CloneView e;
    e.tex = t;
    e.kind = kind;
    memcpy(e.desc, desc, n);
    HRESULT hr = E_FAIL;
    if (kind == 0) {
        ComPtr<ID3D11RenderTargetView> v;
        hr = g_g.dev->CreateRenderTargetView(t, (const D3D11_RENDER_TARGET_VIEW_DESC*)desc, &v);
        e.v = v;
    } else if (kind == 2) {
        ComPtr<ID3D11ShaderResourceView> v;
        hr = g_g.dev->CreateShaderResourceView(t, (const D3D11_SHADER_RESOURCE_VIEW_DESC*)desc, &v);
        e.v = v;
    } else {
        ComPtr<ID3D11DepthStencilView> v;
        hr = g_g.dev->CreateDepthStencilView(t, (const D3D11_DEPTH_STENCIL_VIEW_DESC*)desc, &v);
        e.v = v;
    }
    if (FAILED(hr) || !e.v) return nullptr;
    g_cloneViews.push_back(e);
    return g_cloneViews.back().v.Get();
}

// ---------------------------------------------------------------- view 1

// View 1 = the eye's focus in the top-left corner of slice 1 (a = fw / w, b = fh / h of the outer size). From outer's
// clip space: focus x_f = sx x + ox w, y_f = sy y + oy w (NDC y up); corner x_c = a x_f + (a - 1) w,
// y_c = b y_f + (1 - b) w, so focus pixel (i, j) lands on pixel (i, j) of the slice. The clip planes keep
// -w <= x_f, y_f <= w (the window, in view 0's clip space). TAA jitter: outer's clip position carries outer's (the
// engine's offset j over the render size, NDC = j / w_px), the focus group's own carries j / fw; x_f then gets
// ox - sx jx / w + jx / fw (and y the same with h and fh).
// B20 K2, the corner layout: the slices are sw x sh (outer w x h smaller in an axis): a and b are over the slices' size,
// and view 0 gets M_0 = outer into the top-left corner (a0 = w / sw, b0 = h / sh), C_0 = outer's frustum
// (-w <= x, y <= w) and the key (mvr_vs.h); outer's jitter in pixels stays as it is.
void BuildRows(Pass& p, const Win& win) {
    double ox = win.ox, oy = win.oy;
    if (p.jitterKnown) {
        // The engine sets the camera for the target it binds and divides the jitter by that target's size, so a target
        // of another size (the clouds' 1/2 size one) has a jitter of its own size.
        const UINT* o = p.otherJit;
        const double w = o[0] ? o[0] : p.w, h = o[0] ? o[1] : p.h, fw = o[0] ? o[2] : p.fw, fh = o[0] ? o[3] : p.fh;
        ox += -win.sx * p.jit[0] / w + p.jit[0] / fw;
        oy += -win.sy * p.jit[1] / h + p.jit[1] / fh;
    }
    // A target of another size (Pass::other): view 1 fills its focus clone's corner of it.
    const double a = p.otherA ? p.otherA : (double)p.fw / p.sw, b = p.otherB ? p.otherB : (double)p.fh / p.sh;
    const double sx = win.sx, sy = win.sy;
    const float window[4] = {(float)sx, (float)ox, (float)sy, (float)oy};
    memcpy(p.window, window, sizeof(window));
    const float rows[8][4] = {
        {(float)(a * sx), 0, 0, (float)(a * ox + a - 1)},
        {0, (float)(b * sy), 0, (float)(b * oy + 1 - b)},
        {0, 0, 1, 0},
        {0, 0, 0, 1},
        {(float)sx, 0, 0, (float)(ox + 1)},
        {(float)-sx, 0, 0, (float)(1 - ox)},
        {0, (float)sy, 0, (float)(oy + 1)},
        {0, (float)-sy, 0, (float)(1 - oy)},
    };
    memcpy(p.rows, rows, sizeof(rows));
    float(*v0)[4] = p.rows + mvrvs::kCbView0Row;
    memset(v0, 0, sizeof(float) * 4 * (mvrvs::kCbRows - mvrvs::kCbView0Row));
    if (!p.corner || p.inst) return;  // the key stays zero: view 0 as drawn
    const double a0 = (double)p.w / p.sw, b0 = (double)p.h / p.sh;
    const float rows0[8][4] = {
        {(float)a0, 0, 0, (float)(a0 - 1)},
        {0, (float)b0, 0, (float)(1 - b0)},
        {0, 0, 1, 0},
        {0, 0, 0, 1},
        {1, 0, 0, 1},
        {-1, 0, 0, 1},
        {0, 1, 0, 1},
        {0, -1, 0, 1},
    };
    memcpy(v0, rows0, sizeof(rows0));
    const uint32_t magic = dxbc::kMvrVsMagic;
    memcpy(&v0[8][0], &magic, sizeof(magic));
}

// PS slot 3 of the forward pass (mvr_ps_patch.h): row 0 = S and O of the screen inputs from view 1's corner map in M
// (x_c = S.x x + o.x w, y_c = S.y y + o.y w; the screen UV scale ssd.xy of the game's VS taken as 1, B2), row 1 = the
// UV scale from the outer-size slice to the focus-size textures, row 2.x = the magic value that turns the view on.
// B20 K4: view 1's screen size V (rows 3 and 4: viewportPixelDimensions = V twice, screenSpaceDimensions.zw = 1 / V in
// place of the game's, the patch replaces them in view 1): outer's w x h in the classic layout (the game's own values),
// focus's fw x fh in the corner layout. The game's PS clamp a texel to vpd - 1 (467 of 599 patched PS in the dump of
// 2026-11-14), so with outer's size there the strip of focus beyond it repeated outer's last row and column. The
// sky dome and fading objects take the pixel of their dither from UV * vpd.xy, so .xy has to be V as well. The
// screen UV is in units of V: S and O scaled by the slices' size over V (kx = sw / Vx), row 1 = V / focus's size.
void PsRows(const Pass& p, float r[dxbc::kMvrPsRows][4]) {
    const float sx = p.rows[0][0], ox = p.rows[0][3], sy = p.rows[1][1], oy = p.rows[1][3];
    const float vx = (float)(p.corner ? p.fw : p.w), vy = (float)(p.corner ? p.fh : p.h);
    const float kx = vx ? (float)p.sw / vx : 1.0f, ky = vy ? (float)p.sh / vy : 1.0f;
    const float rows[dxbc::kMvrPsRows][4] = {{sx * kx, sy * ky, 0.5f * (1 + ox - sx) * kx, 0.5f * (1 - oy - sy) * ky},
                                             {vx / p.fw, vy / p.fh, 1, 1},
                                             {},
                                             {vx, vy, vx, vy},
                                             {0, 0, vx ? 1 / vx : 0, vy ? 1 / vy : 0}};
    static_assert(dxbc::kMvrPsRows == 5 && dxbc::kMvrPsConstRow == 3, "rows 3 and 4: the screen constants");
    memcpy(r, rows, sizeof(rows));
    const uint32_t magic = dxbc::kMvrPsMagic;
    memcpy(&r[2][0], &magic, sizeof(magic));
}

// At the pass's patched VS sets until this frame's jitter is known (the engine sets it while it records the pass,
// before the first replayed draw).
void FillM(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    const bool want = Cfg().mvrJitterFix;
    if (p.mFilled && (!want || p.jitterKnown || p.jitterTries >= 64)) return;
    float j[2] = {};
    const bool known = want && (++p.jitterTries, FrameJitter(j));
    if (p.mFilled && !known) return;
    p.jitterKnown = known;
    if (known) memcpy(p.jit, j, sizeof(j));
    BuildRows(p, g_win[p.eye]);
    UploadRows(c);
    Internal in;
    if (p.forward || g_gbufPsOn) {
        float r[dxbc::kMvrPsRows][4];
        PsRows(p, r);
        c->UpdateSubresource(g_g.psRowsCb.Get(), 0, nullptr, r, 0, 0);
    }
    p.mFilled = true;
}

// ---------------------------------------------------------------- outer's pass

void PassFailed(Pass& p, const char* why) {
    if (!p.failed) p.why = why;
    p.failed = true;
}

// The forward pass (B9c) draws over what the earlier tasks left, so each copy gets it at its first bind or clear:
// slice 0 = the game's texture, the corner of slice 1 = focus's clone (focus L's G-buffer from the stash, its SSAO and
// lights from the early run; the depth through PSDepthIn, D3D11 copies no part of a depth texture).
// B12: a shader view (Texture2DMS, `fmt`) of a multisampled focus clone: on the clone itself when it has the bind,
// else on a copy of it (a multisampled texture keeps its render target or depth bind).
struct MsScratch {
    ComPtr<ID3D11Texture2D> tex;
    D3D11_TEXTURE2D_DESC desc{};
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11ShaderResourceView> srv;
};
std::vector<MsScratch> g_msScratch;
void ResetMsScratch() { g_msScratch.clear(); }
ID3D11ShaderResourceView* ReadableMs(ID3D11DeviceContext* c, ID3D11Texture2D* t, DXGI_FORMAT fmt) {
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = fmt;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    if (d.BindFlags & D3D11_BIND_SHADER_RESOURCE)
        return static_cast<ID3D11ShaderResourceView*>(CloneViewOf(t, 2, &sv, sizeof(sv)));
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE |
                  ((d.BindFlags & D3D11_BIND_DEPTH_STENCIL) ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET);
    d.MiscFlags = 0;
    d.CPUAccessFlags = 0;
    d.Usage = D3D11_USAGE_DEFAULT;
    MsScratch* s = nullptr;
    for (MsScratch& e : g_msScratch)
        if (SameLayout(e.desc, d) && e.fmt == fmt) s = &e;
    if (!s) {
        if (g_msScratch.size() >= 4) g_msScratch.clear();
        MsScratch e;
        e.desc = d;
        e.fmt = fmt;
        if (FAILED(g_g.dev->CreateTexture2D(&d, nullptr, &e.tex)) ||
            FAILED(g_g.dev->CreateShaderResourceView(e.tex.Get(), &sv, &e.srv)))
            return nullptr;
        g_msScratch.push_back(std::move(e));
        s = &g_msScratch.back();
    }
    Internal in;
    c->CopySubresourceRegion(s->tex.Get(), 0, 0, 0, 0, t, 0, nullptr);
    return s->srv.Get();
}

// `src` (w x h) into the top-left corner of slice `slice` of copy cp's depth through PSDepthIn (D3D11 copies no part of
// a depth texture): slice 1 from focus's clone (w x h = focus's size), B20 K4: slice 0 from outer's clone in the corner
// layout (outer's size; single-sample only). `scratch`: the shader-readable copy of `src`, kept for the next frames.
bool DepthIn(ID3D11DeviceContext* c, Copy& cp, ID3D11Texture2D* src, UINT slice, UINT w, UINT h,
             ComPtr<ID3D11Texture2D>& scratch) {
    DXGI_FORMAT dsvF, srvF;
    DepthFormats(cp.desc.Format, dsvF, srvF);
    if (dsvF == DXGI_FORMAT_UNKNOWN || srvF == DXGI_FORMAT_UNKNOWN || slice >= cp.slices) return false;
    const bool ms = cp.desc.SampleDesc.Count > 1;
    if (ms && slice != 1) return false;
    ComPtr<ID3D11DepthStencilView> more;
    ComPtr<ID3D11DepthStencilView>& dsv = slice > 1 ? more : slice ? cp.slice1Dsv : cp.slice0Dsv;
    if (!dsv) {
        D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = dsvF;
        if (ms) {
            dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
            dv.Texture2DMSArray = {slice, 1};
        } else {
            dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
            dv.Texture2DArray = {0, slice, 1};
        }
        if (FAILED(g_g.dev->CreateDepthStencilView(cp.arr.Get(), &dv, &dsv))) return false;
    }
    if (ms) {  // B12: per sample
        ID3D11ShaderResourceView* v = ReadableMs(c, src, srvF);
        if (!v) return false;
        Internal in;
        Saved s;
        s.Save(c);
        c->OMSetRenderTargets(0, nullptr, dsv.Get());
        c->PSSetShaderResources(0, 1, &v);
        FullScreen(c, g_g.psDepthInMs.Get(), g_g.dssWrite.Get(), w, h);
        ID3D11ShaderResourceView* none = nullptr;
        c->PSSetShaderResources(0, 1, &none);
        s.Restore(c);
        return true;
    }
    D3D11_TEXTURE2D_DESC cd{};
    src->GetDesc(&cd);
    cd.MipLevels = 1;
    cd.ArraySize = 1;
    cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    cd.MiscFlags = 0;
    cd.CPUAccessFlags = 0;
    cd.Usage = D3D11_USAGE_DEFAULT;
    D3D11_TEXTURE2D_DESC have{};
    if (scratch) scratch->GetDesc(&have);
    if (!scratch || !SameLayout(have, cd)) {
        scratch.Reset();
        if (FAILED(g_g.dev->CreateTexture2D(&cd, nullptr, &scratch))) return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = srvF;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D = {0, 1};
    ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(g_g.dev->CreateShaderResourceView(scratch.Get(), &sv, &srv))) return false;
    Internal in;
    c->CopySubresourceRegion(scratch.Get(), 0, 0, 0, 0, src, 0, nullptr);
    Saved s;
    s.Save(c);
    c->OMSetRenderTargets(0, nullptr, dsv.Get());
    ID3D11ShaderResourceView* v = srv.Get();
    c->PSSetShaderResources(0, 1, &v);
    FullScreen(c, g_g.psDepthIn.Get(), g_g.dssWrite.Get(), w, h);
    ID3D11ShaderResourceView* none = nullptr;
    c->PSSetShaderResources(0, 1, &none);
    s.Restore(c);
    return true;
}

// B12: focus's multisampled color clone into the corner of slice 1, sample by sample.
bool ColorInMs(ID3D11DeviceContext* c, Copy& cp, ID3D11Texture2D* clone) {
    if (cp.viewFmt == DXGI_FORMAT_UNKNOWN) return false;
    if (!cp.slice1Rtv) {
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = cp.viewFmt;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
        rv.Texture2DMSArray = {1, 1};
        if (FAILED(g_g.dev->CreateRenderTargetView(cp.arr.Get(), &rv, &cp.slice1Rtv))) return false;
    }
    ID3D11ShaderResourceView* v = ReadableMs(c, clone, cp.viewFmt);
    if (!v) return false;
    ColorPassMs(c, v, cp.slice1Rtv.Get(), g_p.fw, g_p.fh, g_g.psColorInMs.Get());
    return true;
}

// The copy behind a view of a copy (-1: none), its color view's format noted (B12).
int CopyOfView(ID3D11View* v) {
    int k = -1;
    if (!v || !FindView(v, &k) || k < 0 || k >= (int)g_copies.size()) return -1;
    Copy& cp = g_copies[k];
    if (!cp.depth && cp.viewFmt == DXGI_FORMAT_UNKNOWN) {
        ComPtr<ID3D11RenderTargetView> rv;
        if (SUCCEEDED(v->QueryInterface(IID_PPV_ARGS(&rv)))) {
            D3D11_RENDER_TARGET_VIEW_DESC d{};
            rv->GetDesc(&d);
            cp.viewFmt = d.Format;
        }
    }
    return k;
}

// A copy of another size (Copy::other): focus's clone (cw x ch, checked at the bind) or, when the pass cleared the
// game's texture before the copy existed, those clears into the corner of slice 1. Null: done; else why not.
const char* FillOtherSlice1(ID3D11DeviceContext* c, Copy& cp, bool skip) {
    Pass& p = g_p;
    ID3D11Texture2D* clone = FocusTarget(cp.orig);
    if (!clone) return "a target of another size without a focus clone";
    D3D11_TEXTURE2D_DESC cd{};
    clone->GetDesc(&cd);
    if (skip) {
        ++p.clearFills;
        return nullptr;
    }
    unsigned cleared = 0;
    for (const OtherClear& oc : g_otherClears) {
        if (oc.res != cp.orig || oc.depth != cp.depth) continue;
        ID3D11View* v = nullptr;
        if (oc.depth) {
            D3D11_DEPTH_STENCIL_VIEW_DESC d = oc.dd;
            if (d.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D) return "a clear of another size not of a 2D view";
            const UINT mip = d.Texture2D.MipSlice;
            d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
            d.Texture2DArray = {mip, 1, 1};
            v = CloneViewOf(cp.arr.Get(), 1, &d, sizeof(d));
        } else {
            D3D11_RENDER_TARGET_VIEW_DESC d = oc.rd;
            if (d.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D) return "a clear of another size not of a 2D view";
            const UINT mip = d.Texture2D.MipSlice;
            d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            d.Texture2DArray = {mip, 1, 1};
            v = CloneViewOf(cp.arr.Get(), 0, &d, sizeof(d));
        }
        if (!v) return "no view on slice 1 for a clear of another size";
        Internal in;
        if (oc.depth)
            c->ClearDepthStencilView((ID3D11DepthStencilView*)v, oc.flags, oc.d, oc.s);
        else
            c->ClearRenderTargetView((ID3D11RenderTargetView*)v, oc.col);
        ++cleared;
    }
    if (cleared) {
        ++p.clearFills;
        return nullptr;
    }
    if (cp.depth) {
        if (!DepthIn(c, cp, clone, 1, cd.Width, cd.Height, g_fwdDepthInOther))
            return "focus's depth of another size could not go into slice 1";
    } else {
        Internal in;
        const D3D11_BOX box{0, 0, 0, cd.Width, cd.Height, 1};
        c->CopySubresourceRegion(cp.arr.Get(), D3D11CalcSubresource(0, 1, cp.desc.MipLevels), 0, 0, 0, clone, 0, &box);
    }
    ++p.copyIns;
    return nullptr;
}

// AMS2's MSAA forward pass starts at far depth (D32, LESS_EQUAL). A clear before the task reaches only
// slice 0. Without an in-pass clear, last frame's focus depth can reject even the sky.
bool ClearFocusDepth(ID3D11DeviceContext* c, const Copy& cp, UINT slice) {
    D3D11_DEPTH_STENCIL_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_D32_FLOAT;
    d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
    d.Texture2DMSArray = {slice, 1};
    auto* v = static_cast<ID3D11DepthStencilView*>(CloneViewOf(cp.arr.Get(), 1, &d, sizeof(d)));
    if (!v) return false;
    Internal in;
    c->ClearDepthStencilView(v, D3D11_CLEAR_DEPTH, 1.0f, 0);
    return true;
}

// Copy k's content: slice 0 = the game's texture, the corner of view 1's slice = focus's clone (once per copy and pass).
// A full clear needs no copy-in. A bind without a draw must not reset focus depth at the end of the pass.
enum class FillReason { Clear, PartialClear, Draw, End };
void FillCopyAt(ID3D11DeviceContext* c, int k, FillReason reason) {
    Pass& p = g_p;
    Copy& cp = g_copies[k];
    cp.pending = false;
    if (cp.filled) return;
    cp.filled = true;
    const bool ms = cp.desc.SampleDesc.Count > 1;
    if (ms) ++p.msTargets;
    const bool skip = reason == FillReason::Clear && cp.desc.MipLevels == 1;
    clones::RawScope raw;  // outer's group: the bind fix would copy the original in place of focus's clone
    const NvU32 views = p.views;
    if (views != 1) SetViews(c, 1);  // the depth copy-in draws
    // B20 K4: in the corner layout the copy is at the slices' size and the game's texture (outer's clone) smaller: it
    // goes into slice 0's top-left corner (a color by copy, the depth by a pass; D3D11 copies no part of a depth or a
    // multisampled texture). The stencil there stays as this frame's G-buffer pass left it in the same copy.
    const bool corner = cp.aw != cp.desc.Width || cp.ah != cp.desc.Height;
    // O3 keep: slice 0 still holds the game's texture, slice 1 focus's clone (FwdKeep)
    int kk = -1;
    for (int j = 0; j < 2; ++j)
        if (p.keepOrig[j] && p.keepOrig[j] == cp.orig) kk = j;
    const bool k0 = kk >= 0 && p.keep0[kk] && !ms, k1 = kk >= 0 && p.keep1[kk] && !ms;
    if (k0 && !cp.native && !skip) {
        ++p.keptIns;
    } else if (!cp.native && !skip) {  // B17: a native copy's slice 0 is the game's texture
        if (corner && ms) {
            PassFailed(p, "a multisampled forward target in the corner layout without its array (B20 K5)");
        } else if (corner && cp.depth) {
            ComPtr<ID3D11Texture2D> src;
            if (cp.desc.MipLevels != 1 || FAILED(cp.orig->QueryInterface(IID_PPV_ARGS(&src))) ||
                !DepthIn(c, cp, src.Get(), cp.base, cp.desc.Width, cp.desc.Height, g_fwdDepthIn0))
                PassFailed(p, "outer's depth could not go into slice 0 (corner layout)");
        } else {
            Internal in;
            for (UINT m = 0; m < cp.desc.MipLevels; ++m)  // the whole source: in the corner layout its top-left part
                c->CopySubresourceRegion(cp.arr.Get(), D3D11CalcSubresource(m, cp.base, cp.desc.MipLevels), 0, 0, 0,
                                         cp.orig, m, nullptr);
        }
    }
    const bool outerSize = cp.tw == p.w && cp.th == p.h;  // B20 K5: an outer slice array's corner too
    // B20 K4: focus's target (outer's clone bound in the corner layout; at the game's size the engine's texture)
    ID3D11Texture2D* clone = outerSize ? FocusTarget(cp.orig) : nullptr;
    D3D11_TEXTURE2D_DESC cd{};
    if (clone) clone->GetDesc(&cd);
    const int fs = outerSize ? FocusSliceOfCopy(cp) : 0;
    if (!outerSize && cp.other) {
        if (const char* why = FillOtherSlice1(c, cp, skip)) PassFailed(p, why);
    } else if (!outerSize) {
        PassFailed(p, "a forward target not at the outer size");
    } else if (fs) {
        // B12 step 5: focus's clone is this slice of the array, so focus's content is in its corner already.
        if (p.lt) NoteOrig(cp.orig);  // focus R's twin is slice 2 (the live track pass notes no early run's binds)
        if (fs != (int)(cp.base + SliceFor(cp))) {
            PassFailed(p, "focus's clone of a forward target is another slice than view 1 draws into");
        } else {
            ++p.sliceTargets;
            if (skip) {
                ++p.clearFills;
                if (cp.depth) p.depthCleared = true;
            } else if (reason == FillReason::Draw && p.live && !p.fwdT && cp.native && ms && cp.depth &&
                       cp.desc.Format == DXGI_FORMAT_R32_TYPELESS) {  // O3 draws on this frame's depth
                if (ClearFocusDepth(c, cp, fs))
                    ++p.focusDepthClears;
                else
                    PassFailed(p, "could not clear the focus MSAA depth slice before drawing");
            }
        }
    } else if (SliceFor(cp) != 1) {
        PassFailed(p, "view 1 in slice 2 of a forward target without focus R's slice clone");
    } else if (!clone) {
        PassFailed(p, "a forward target without a focus clone");
    } else if (cd.Width != p.fw || cd.Height != p.fh || cd.Format != cp.desc.Format ||
               cd.SampleDesc.Count != cp.desc.SampleDesc.Count || cd.SampleDesc.Quality != cp.desc.SampleDesc.Quality) {
        PassFailed(p, "a forward target's focus clone of another size or format");
    } else if (skip) {
        ++p.clearFills;
        if (cp.depth) p.depthCleared = true;
    } else if (k1) {
        ++p.keptIns;
    } else if (!cp.depth && ms && p.depthCleared && g_msColorSkip) {
        // B12: a multisampled forward pass that starts from a cleared depth shades its color from scratch (in AMS2 the
        // opaque sky dome covers every sample first), so focus's old color in slice 1 is not needed.
        ++p.colorSkips;
    } else if (!cp.depth) {
        if (ms) {
            if (ColorInMs(c, cp, clone))
                ++p.copyIns;
            else
                PassFailed(p, "focus's multisampled color could not go into slice 1");
        } else {
            Internal in;
            const D3D11_BOX box{0, 0, 0, p.fw, p.fh, 1};
            c->CopySubresourceRegion(cp.arr.Get(), D3D11CalcSubresource(0, cp.base + 1, cp.desc.MipLevels), 0, 0, 0, clone, 0,
                                     &box);
            ++p.copyIns;
        }
    } else if (DepthIn(c, cp, clone, cp.base + 1, p.fw, p.fh, g_fwdDepthIn)) {
        ++p.copyIns;
    } else {
        PassFailed(p, "focus's depth could not go into slice 1");
    }
    if (views != 1) SetViews(c, views);
}

// A clear of the copy behind `v` (B12: one of all of it gives no copy-in).
void FillCopy(ID3D11DeviceContext* c, ID3D11View* v, bool cleared) {
    const int k = CopyOfView(v);
    if (k >= 0) FillCopyAt(c, k, cleared ? FillReason::Clear : FillReason::PartialClear);
}

// A bind: the copy gets its content before the next draw (B12: the game often binds and then clears).
void MarkPending(ID3D11View* v) {
    const int k = CopyOfView(v);
    if (k >= 0 && !g_copies[k].filled) g_copies[k].pending = true;
}

// Before a draw of the forward pass and at the end of its MVR part.
void FlushPending(ID3D11DeviceContext* c, FillReason reason) {
    for (int k = 0; k < (int)g_copies.size(); ++k)
        if (g_copies[k].pending) FillCopyAt(c, k, reason);
}

// The live track map for view 1 (B9d run 5): outer's map (bound by the game, outer size) read in the eye's focus window
// into a focus-size texture once per forward pass (B13: and once per G-buffer pass). Focus's own map is drawn only
// later, in its group. Null: none (the draw counts as a screen texture without a copy).
struct LiveTrackMap {
    ComPtr<ID3D11Texture2D> tex;
    D3D11_TEXTURE2D_DESC desc{};
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11RenderTargetView> rtv;
};
LiveTrackMap g_liveTrack;
// With DLSS SR outer's map has outer's render size: read in the focus window, its thin parts (the far edge of the
// track, kerbs, verges) come out in focus stretched into blocks that move with the jitter. So quad's EarlyMap draws
// focus's own map right before outer's G-buffer pass (EarlyMapWanted), and view 1 of both passes reads a view of
// focus's target in place of the window.
struct EarlyLiveTrack {
    ID3D11Texture2D* tex = nullptr;  // focus's target the view is of (only compared)
    UINT slice = 0;                  // focus's slice of the game's array (0: a texture of its own)
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11ShaderResourceView> srv;
};
EarlyLiveTrack g_ltEarly[2];
uint64_t g_ltEarlyFrame[2] = {};  // the frame of the eye's latest early map without an engine fault
bool g_ltEarlyOn = true;          // [debug] mvr_livetrack_early (live)
int g_ltMvr = 1;                  // [debug] mvr_livetrack_mvr (live): 0 off, 1 on, 2 compare (diagnosis)
uint64_t g_ltMvrFrame[2] = {};    // the frame in which outer's CLiveTrackRender drew focus's map with MVR
// Mode 2: the pass's corners per eye and colour target (the engine's texture behind it: only compared), and the
// comparison shot with the early run's map of the same frame.
constexpr int kLtCmpTargets = 4;  // the game's live track pass has 4 colors
struct LtCompare {
    ComPtr<ID3D11Texture2D> tex[2][kLtCmpTargets];
    ComPtr<ID3D11Texture2D> early[2][kLtCmpTargets];  // the early run's map when focus's clone is a slice of an array
    ID3D11Resource* orig[2][kLtCmpTargets] = {};
    int n[2] = {};
    uint64_t shotFrame = 0;  // the frame of the shot being taken (0: none)
    double lastShotMs = 0;
    uint64_t shots = 0;
};
LtCompare g_ltCmp;
// The view 1 jitter of the eye's live track pass in this frame, against its G-buffer pass's (both through FillM).
struct LtJitter {
    uint64_t frame = 0;
    bool known = false;
    float jit[2] = {};
};
LtJitter g_ltJit[2];
void ResetLtViews();  // below
void ResetLiveTrack() {
    g_liveTrack = LiveTrackMap{};
    ResetLtViews();
    if (g_ltCmp.shotFrame) shots::Cancel();
    g_ltCmp = LtCompare{};
    for (EarlyLiveTrack& m : g_ltEarly) m = EarlyLiveTrack{};
}

void EarlyMapMiss(const char* why) {
    AddReason(g_lts.earlyMissed, why);
    AddReason(g_ltot.earlyMissed, why);
}

// What focus's early live track map draws into for the engine target behind `r`, at focus's view size also with DLSS
// SR (EarlyMap in quad.cpp): its view-size clone, or with focus at the game's size the engine's texture itself.
ID3D11Texture2D* FocusViewTarget(ID3D11Resource* r) {
    if (!r) return nullptr;
    if (g_cloneFn) return g_cloneFn(r);
    ID3D11Resource* e = EngineOf(r);
    if (ID3D11Texture2D* t = clones::CloneOf(e, clones::Focus)) return t;
    if (!e || !g_sz.gw || g_sz.fw != g_sz.gw || g_sz.fh != g_sz.gh || g_focusOwn) return nullptr;
    ComPtr<ID3D11Texture2D> t;
    if (FAILED(e->QueryInterface(IID_PPV_ARGS(&t)))) return nullptr;
    return t.Get();
}

// View 1's map from focus's early run in this frame (null: none, the reason counted when there was a run): a view of
// focus's view-size target behind outer's map `r` (FocusViewTarget; at the game's size it may be focus's slice of the
// game's three-slice array). The PS reads it by UV, so with DLSS SR the map is larger than view 1's slice.
ID3D11ShaderResourceView* EarlyMapSrv(int eye, ID3D11Resource* r, DXGI_FORMAT fmt, ID3D11Texture2D** tex) {
    if (eye < 0 || eye > 1 || g_ltEarlyFrame[eye] != g_frame) return nullptr;
    ID3D11Texture2D* t = FocusViewTarget(r);
    if (!t) {
        EarlyMapMiss("no focus target of the map");
        return nullptr;
    }
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    const UINT slice = d.ArraySize >= 3 ? (UINT)FocusViewSliceOf(r, eye) : 0;
    // Focus's view size, or the game's (clones::SetLiveTrackFull: the map's clone at the game's size).
    const bool sized = (d.Width == g_sz.fw && d.Height == g_sz.fh) || (d.Width == g_sz.gw && d.Height == g_sz.gh);
    if (!sized || (d.ArraySize != 1 && !slice) || d.SampleDesc.Count != 1 ||
        !(d.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
        EarlyMapMiss("focus's map is not a single texture or a slice at focus's view size or the game's");
        return nullptr;
    }
    EarlyLiveTrack& m = g_ltEarly[eye];
    if (m.tex != t || m.slice != slice || m.fmt != fmt || !m.srv) {
        m = EarlyLiveTrack{};
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = fmt;
        if (slice) {
            sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            sv.Texture2DArray = {0, d.MipLevels, slice, 1};
        } else {
            sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sv.Texture2D = {0, d.MipLevels};
        }
        if (FAILED(g_g.dev->CreateShaderResourceView(t, &sv, &m.srv))) {
            m = EarlyLiveTrack{};
            EarlyMapMiss("no shader view of focus's map");
            return nullptr;
        }
        m.tex = t;
        m.slice = slice;
        m.fmt = fmt;
    }
    *tex = t;
    return m.srv.Get();
}

ID3D11ShaderResourceView* LiveTrackSrv(ID3D11DeviceContext* c, ID3D11ShaderResourceView* g) {
    Pass& p = g_p;
    if (p.liveTrackDone)
        return !p.liveTrackOk ? nullptr : p.liveTrackEarly ? g_ltEarly[p.eye].srv.Get() : g_liveTrack.srv.Get();
    p.liveTrackDone = true;
    auto fail = [&]() -> ID3D11ShaderResourceView* {
        ++(p.forward ? g_fs.liveTrackFails : g_st.liveTrackFails);
        ++(p.forward ? g_ftot.liveTrackFails : g_tot.liveTrackFails);
        return nullptr;
    };
    ComPtr<ID3D11Resource> r;
    g->GetResource(&r);
    bool ok = false;
    const D3D11_TEXTURE2D_DESC d = DescOf(r.Get(), &ok);
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    g->GetDesc(&sv);
    // The game's view of its three-slice array (the live track pass's targets) sees slice 0: outer's map.
    if (!ok || d.Width != p.w || d.Height != p.h || (d.ArraySize != 1 && !(d.ArraySize >= 3 && IsNative(r.Get()))) ||
        d.SampleDesc.Count != 1 || sv.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
        return fail();
    ID3D11Texture2D* early = nullptr;
    if (ID3D11ShaderResourceView* v = EarlyMapSrv(p.eye, r.Get(), sv.Format, &early)) {
        p.liveTrackOk = p.liveTrackEarly = true;
        ++(p.forward ? g_fs.liveTracks : g_st.liveTracks);
        ++(p.forward ? g_ftot.liveTracks : g_tot.liveTracks);
        ++g_lts.earlyUsed[p.eye];
        ++g_ltot.earlyUsed[p.eye];
        return v;
    }
    D3D11_TEXTURE2D_DESC want = d;
    want.Width = p.fw;
    want.Height = p.fh;
    want.MipLevels = 1;
    want.ArraySize = 1;
    want.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    want.MiscFlags = 0;
    want.CPUAccessFlags = 0;
    want.Usage = D3D11_USAGE_DEFAULT;
    LiveTrackMap& m = g_liveTrack;
    if (!m.tex || !SameLayout(m.desc, want) || m.fmt != sv.Format) {
        m = LiveTrackMap{};
        D3D11_SHADER_RESOURCE_VIEW_DESC s2{};
        s2.Format = sv.Format;
        s2.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        s2.Texture2D = {0, 1};
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = sv.Format;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(g_g.dev->CreateTexture2D(&want, nullptr, &m.tex)) ||
            FAILED(g_g.dev->CreateShaderResourceView(m.tex.Get(), &s2, &m.srv)) ||
            FAILED(g_g.dev->CreateRenderTargetView(m.tex.Get(), &rv, &m.rtv))) {
            m = LiveTrackMap{};
            return fail();
        }
        m.desc = want;
        m.fmt = sv.Format;
    }
    const Win& w = g_win[p.eye];
    const float origin[2] = {(float)((1 - 1 / w.sx - w.ox / w.sx) / 2), (float)((1 - 1 / w.sy + w.oy / w.sy) / 2)};
    const float scale[2] = {(float)(1 / w.sx), (float)(1 / w.sy)};
    const NvU32 views = p.views;
    if (views != 1) SetViews(c, 1);
    MaskPass(c, g, m.rtv.Get(), p.fw, p.fh, origin, scale, g_g.psBlit.Get());
    if (views != 1) SetViews(c, views);
    p.liveTrackOk = true;
    ++(p.forward ? g_fs.liveTracks : g_st.liveTracks);
    ++(p.forward ? g_ftot.liveTracks : g_tot.liveTracks);
    if (p.eye == 0 || p.eye == 1) {
        ++g_lts.windowUsed[p.eye];
        ++g_ltot.windowUsed[p.eye];
    }
    return m.srv.Get();
}

// O1 step 3 ([debug] mvr_state_track, live): an MVR draw takes the PS state it needs (the shader, PS slot 3, the views
// at its screen texture slots) from the hooks instead of PS*Get* (each AddRef, Release and the runtime's own work).
// 0 = PS*Get* at every draw (as before); 1 = from the hooks; 2 = from the hooks, checked against PS*Get* (the read-back
// is used; mismatches counted and logged). The hooks' state is valid for what they saw since the pass began: each pass
// starts a new epoch (NewStateEpoch), the first draw that needs a slot not set since reads it back once.
int g_trackMode = 1;
bool g_cbTracked = false;  // PSSetConstantBuffers and PSSetConstantBuffers1 hooked
ID3D11Buffer* g_cb3 = nullptr;  // PS slot 3 of the immediate context as the hooks saw it set (not referenced)
uint32_t g_cb3Epoch = 0, g_cbEpoch = 1;
struct TrackStats {
    uint64_t checks = 0, misPs = 0, misCb = 0, misSrv = 0, cbReads = 0;
    uint64_t fourChecks = 0, misFour = 0;  // draws with four views (FourVerify)
};
TrackStats g_trk, g_trkTot;
// The forward pass's latest screen texture view per t21..t25 slot and its focus view (CloneSrv; the game view is held
// by g_srvClones, so its address stays its own).
ID3D11ShaderResourceView* g_texIn[mvrps::kTextures] = {};
ID3D11ShaderResourceView* g_texOut[mvrps::kTextures] = {};

void NewStateEpoch() {
    sunfx::NewPsEpoch();
    clones::NewPsViewEpoch();
    ++g_cbEpoch;
    memset(g_texIn, 0, sizeof(g_texIn));
    memset(g_texOut, 0, sizeof(g_texOut));
}
// From the PSSetConstantBuffers(1) hooks: a bind on context c from slot `start`, `num` buffers.
void NotePsCb(ID3D11DeviceContext* c, UINT start, UINT num, ID3D11Buffer* const* b) {
    if (start > mvrps::kCbSlot || start + num <= mvrps::kCbSlot || c != Imm()) return;
    g_cb3 = b ? b[mvrps::kCbSlot - start] : nullptr;
    g_cb3Epoch = g_cbEpoch;
}
ID3D11PixelShader* GetPs(ID3D11DeviceContext* c) {
    ID3D11PixelShader* ps = nullptr;
    c->PSGetShader(&ps, nullptr, nullptr);
    if (ps) ps->Release();  // the context keeps it bound
    return ps;
}
ID3D11Buffer* GetCb3(ID3D11DeviceContext* c) {
    ID3D11Buffer* b = nullptr;
    c->PSGetConstantBuffers(mvrps::kCbSlot, 1, &b);
    if (b) b->Release();
    return b;
}
ID3D11ShaderResourceView* GetSrv(ID3D11DeviceContext* c, UINT slot) {
    ID3D11ShaderResourceView* v = nullptr;
    c->PSGetShaderResources(slot, 1, &v);
    if (v) v->Release();
    return v;
}
// The bound PS, PS slot 3 and the view at PS slot `slot` for an MVR draw (not referenced; valid while bound).
ID3D11PixelShader* DrawPs(ID3D11DeviceContext* c) {
    if (g_trackMode == 0) {
        hookprof::Count(hookprof::CPsGet);
        return GetPs(c);
    }
    ID3D11PixelShader* ps = sunfx::CurrentPs(c);
    if (g_trackMode == 1) return ps;
    ID3D11PixelShader* real = GetPs(c);
    ++g_trk.checks;
    if (real != ps) ++g_trk.misPs;
    return real;
}
ID3D11Buffer* DrawCb3(ID3D11DeviceContext* c) {
    if (g_trackMode == 0) {
        hookprof::Count(hookprof::CPsGet);
        return GetCb3(c);
    }
    ID3D11Buffer* b = g_cb3;
    if (!g_cbTracked || g_cb3Epoch != g_cbEpoch) {
        b = GetCb3(c);
        hookprof::Count(hookprof::CPsGet);
        ++g_trk.cbReads;
        if (g_cbTracked) {
            g_cb3 = b;
            g_cb3Epoch = g_cbEpoch;
        }
    }
    if (g_trackMode == 1) return b;
    ID3D11Buffer* real = GetCb3(c);
    if (real != b) ++g_trk.misCb;
    return real;
}
ID3D11ShaderResourceView* DrawSrv(ID3D11DeviceContext* c, UINT slot) {
    if (g_trackMode == 0) {
        hookprof::Count(hookprof::CPsGet);
        return GetSrv(c, slot);
    }
    ID3D11ShaderResourceView* v = clones::PsView(c, slot);
    if (g_trackMode == 1) return v;
    ID3D11ShaderResourceView* real = GetSrv(c, slot);
    if (real != v) ++g_trk.misSrv;
    return real;
}

// O1: the latest t21..t26 a forward draw bound in this pass (not referenced) and clones::PsHighSlotsGen right after
// that bind; a draw with the same views and no PS bind at those slots since skips its own (96% of them in the game).
// The G-buffer pass the same for its t26. Reset at every pass begin.
static_assert(mvrps::kTexBase >= clones::kPsWatchSlot, "clones must count the binds at t21..t26");
ID3D11ShaderResourceView* g_lastTex[mvrps::kTextures] = {};
uint32_t g_lastTexGen = 0;
bool g_lastTexOk = false;
bool g_texSkipOn = true;  // [debug] mvr_bind_skip (live)
void ResetLastTex() {
    memset(g_lastTex, 0, sizeof(g_lastTex));
    g_lastTexOk = false;
    NewStateEpoch();
}
// True: these views are bound at t21.. (count `n` from mvrps::kTexBase + first) by this pass's latest bind and nothing
// bound PS slots there since; else they get bound and noted.
bool BindTex(ID3D11DeviceContext* c, UINT first, UINT n, ID3D11ShaderResourceView* const* tex) {
    const bool same = g_texSkipOn && g_lastTexOk && !memcmp(g_lastTex + first, tex, n * sizeof(*tex)) &&
                      clones::PsHighSlotsGen() == g_lastTexGen;
    hookprof::Count(hookprof::CTexBind);
    if (same) {
        hookprof::Count(hookprof::CTexBindSame);
        return true;
    }
    {
        Internal in;
        clones::RawScope raw;
        c->PSSetShaderResources(mvrps::kTexBase + first, n, tex);
    }
    // A partial bind leaves the other slots as they were, unknown here unless noted: never equal to a real bind.
    if (!g_lastTexOk && n != mvrps::kTextures) memset(g_lastTex, 0xFF, sizeof(g_lastTex));
    memcpy(g_lastTex + first, tex, n * sizeof(*tex));
    g_lastTexOk = true;
    g_lastTexGen = clones::PsHighSlotsGen();
    return false;
}

// The view of a screen texture on its focus clone, with the game view's description (null: no clone). `held`: the
// game view is in g_srvClones (its address cannot be reused while there).
ID3D11ShaderResourceView* CloneSrv(ID3D11ShaderResourceView* v, bool& held) {
    held = true;
    for (const SrvClone& e : g_srvClones)
        if (e.game.Get() == v && e.eye == g_p.eye) return e.clone.Get();
    SrvClone e;
    e.game = v;
    e.eye = g_p.eye;
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    // B20 K4: FocusTarget (focus's screen textures at the game's size are the engine's, or focus R's twins of them).
    // B20 K5b: a slice clone (the G-buffer's colors) gets a view of focus's slice of the array; a multisampled one has
    // none here (B12 step 5: no screen texture of its own pass; the draw counts as a screen texture miss).
    const int fs = FocusSliceOf(r.Get(), g_p.eye);
    if (ID3D11Texture2D* clone = FocusTarget(r.Get())) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        v->GetDesc(&d);
        bool ok = true;
        if (fs) {
            if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) {
                const D3D11_TEX2D_SRV t = d.Texture2D;
                d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
                d.Texture2DArray = {t.MostDetailedMip, t.MipLevels, (UINT)fs, 1};
            } else if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY) {
                d.Texture2DArray.FirstArraySlice = (UINT)fs;
                d.Texture2DArray.ArraySize = 1;
            } else {
                ok = false;
            }
        }
        if (!ok || FAILED(g_g.dev->CreateShaderResourceView(clone, &d, &e.clone))) e.clone.Reset();
    }
    held = g_srvClones.size() < kSrvClonesMax;
    if (!held) return nullptr;  // e's views go with it: nothing to bind (a screen texture miss)
    g_srvClones.push_back(e);
    return g_srvClones.back().clone.Get();
}

// A color copy's slice 0 into the game's texture (in the corner layout its corner).
void BackColor(ID3D11DeviceContext* c, const Copy& cp) {
    const bool corner = cp.aw != cp.desc.Width || cp.ah != cp.desc.Height;
    for (UINT m = 0; m < cp.desc.MipLevels; ++m) {
        const D3D11_BOX box{0, 0, 0, std::max(1u, cp.desc.Width >> m), std::max(1u, cp.desc.Height >> m), 1};
        c->CopySubresourceRegion(cp.orig, D3D11CalcSubresource(m, 0, cp.desc.MipLevels), 0, 0, 0, cp.arr.Get(),
                                 D3D11CalcSubresource(m, cp.base, cp.desc.MipLevels), corner ? &box : nullptr);
    }
}

bool g_compositeLogged = false;

// Before a draw that lays a texture over the pass's targets (mvrps::Info::composite; the game draws its clouds into a
// 1/2 size target and lays them over the sky in the same pass). What the pass drew into that texture is still in its
// copy, so PSComposite reads the copy, each view its own slice. Another shader (or one view) reads the game's texture:
// it gets outer's image now, and the pass fails, as view 1 would show outer's image too (focus runs its own pass).
void CompositeDraw(ID3D11DeviceContext* c, const mvrps::Info& info) {
    Pass& p = g_p;
    ComPtr<ID3D11ShaderResourceView> v = DrawSrv(c, mvrps::kCompositeSlot);
    Copy* src = nullptr;
    if (v) {
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        for (Copy& cp : g_copies)
            if (cp.orig == r.Get() && cp.used && cp.filled && !cp.native && !cp.depth && cp.desc.SampleDesc.Count == 1) {
                src = &cp;
                break;
            }
    }
    ID3D11Buffer* cb = g_g.psRowsCb.Get();  // PSComposite draws as the game's shader
    if (src) {
        ID3D11Texture2D* clone = src->other ? FocusTarget(src->orig) : nullptr;
        D3D11_TEXTURE2D_DESC cd{};
        if (clone) clone->GetDesc(&cd);
        const float w1 = (float)(src->other ? cd.Width : p.fw), h1 = (float)(src->other ? cd.Height : p.fh);
        const float aw = (float)src->aw, ah = (float)src->ah, w0 = (float)src->tw, h0 = (float)src->th;
        ID3D11ShaderResourceView* arr = nullptr;
        if (info.compositePs && p.vsPatched && !p.other && (!p.corner || p.vpScale == 1) && w1 && h1) {
            D3D11_SHADER_RESOURCE_VIEW_DESC d{};
            v->GetDesc(&d);
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            d.Texture2DArray = {0, 1, src->base, src->base ? 2 : src->slices};
            arr = static_cast<ID3D11ShaderResourceView*>(CloneViewOf(src->arr.Get(), 2, &d, sizeof(d)));
        }
        if (arr) {
            // The largest UV as the game's shader has it (1 - 1 / the target's size), at most half a texel inside.
            auto last = [](float src, float target, float size) {
                return std::min(src * (1 - 1 / target), src - 0.5f) / size;
            };
            float rows[mvrps::kCompositeRows][4] = {{w0 / aw, h0 / ah, last(w0, (float)p.w, aw), last(h0, (float)p.h, ah)},
                                                    {w1 / aw, h1 / ah, last(w1, (float)p.fw, aw), last(h1, (float)p.fh, ah)},
                                                    {},
                                                    {1.0f / p.w, 1.0f / p.h, 1.0f / p.fw, 1.0f / p.fh}};
            const uint32_t magic[2] = {mvrps::kCompositeMagic, src->other ? 1u : (uint32_t)SliceFor(*src)};
            memcpy(rows[2], magic, sizeof(magic));
            cb = g_g.compositeCb.Get();
            Internal in;
            c->UpdateSubresource(cb, 0, nullptr, rows, 0, 0);
            ID3D11ShaderResourceView* tex[mvrps::kTextures] = {arr};
            BindTex(c, 0, mvrps::kTextures, tex);
            g_lastTexOk = false;  // the next pass that draws into the copy takes this view off the slot
            ++p.composites;
            if (!g_compositeLogged) {
                g_compositeLogged = true;
                Log("MVR forward: outer %s's live pass lays its %u x %u target over its own ones (the game's clouds): each "
                    "view reads its own image of it (outer %.0f x %.0f, focus %.0f x %.0f in a copy of %u x %u)",
                    kEye[p.eye & 1], src->desc.Width, src->desc.Height, w0, h0, w1, h1, src->aw, src->ah);
            }
        } else {
            Internal in;
            clones::RawScope raw;
            BackColor(c, *src);
            PassFailed(p, "a draw reads a target of this pass by a shader that is not known");
        }
    }
    if (info.compositePs && DrawCb3(c) != cb) {
        Internal in;
        c->PSSetConstantBuffers(mvrps::kCbSlot, 1, &cb);
    }
}

// Before each draw of the forward pass: two views when the VS and the PS are right for view 1 (VS patched; PS
// patched or not needing it), else one; a patched PS gets the rows in slot 3 and focus's copies of its screen textures.
bool SwitchOther(ID3D11DeviceContext* c);  // below
void EndMvr(ID3D11DeviceContext* c, bool rebind);

// By instancing the view number is an output of the patched VS: behind another VS a patched PS must not see the rows'
// magic value (the input is undefined there).
void DropPsRows(ID3D11DeviceContext* c) {
    if (DrawCb3(c) != g_g.psRowsCb.Get()) return;
    Internal in;
    c->PSSetConstantBuffers(mvrps::kCbSlot, 1, &g_p.psSlot3);
}

// Outer's live track pass: a draw whose PS reads one of the pass's targets (a blur of a mask drawn before it). The pass
// draws into slice 0 of its copy, so the engine's texture behind that view still holds the last frame's map (outer would
// read it a frame late) and view 1 would read outer's map, not focus's. The MVR part ends before the draw (slice 0 back:
// outer draws on in its own targets) and LtLastDraw draws it once more on focus's map, else the early run draws focus's
// map. True: ended.
constexpr UINT kLtReadSlots = 16;
const char* LtLastDraw(ID3D11DeviceContext* c, const DrawCall* call);  // below
bool LtSelfRead(ID3D11DeviceContext* c, const DrawCall* call) {
    Pass& p = g_p;
    for (UINT s = 0; s < kLtReadSlots; ++s) {
        ID3D11ShaderResourceView* v = DrawSrv(c, s);
        if (!v) continue;
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        int k = 0;
        for (const Copy& cp : g_copies) {
            if (!cp.used) continue;
            if (cp.orig == r.Get()) {
                const unsigned draw = p.draws + 1;
                const char* why = LtLastDraw(c, call);
                if (why) {
                    PassFailed(p, why);
                    if (p.part == PartMvr) EndMvr(c, true);
                }
                static int logs = 0;
                if (logs < 4) {
                    ++logs;
                    const D3D11_TEXTURE2D_DESC d = cp.desc;
                    Log("MVR live track: outer %s's draw %u reads the pass's target %d (%ux%u fmt %d%s) at PS t%u: the MVR "
                        "part ends before it, %s (frame %llu)",
                        kEye[p.eye & 1], draw, k, d.Width, d.Height, (int)d.Format, cp.depth ? ", depth" : "", s,
                        why ? why : "the draw again on focus's map", (unsigned long long)g_frame);
                }
                return true;
            }
            ++k;
        }
    }
    return false;
}

void ForwardDraw(ID3D11DeviceContext* c, const DrawCall* call) {
    Pass& p = g_p;
    if (p.paused && p.otherCand && !p.failed) SwitchOther(c);
    if (p.paused) {
        ++p.pausedDraws;
        ++p.draws;
        ++p.plainDraws;
        if (p.views != 1 && SetViews(c, 1)) p.views = 1;
        if (p.inst && !p.vsPatched) DropPsRows(c);
        if (p.diag) DiagDraw(c, "forward (paused)", -1);
        return;
    }
    if (p.lt && LtSelfRead(c, call)) {
        ++p.draws;
        if (!p.ltDone) ++p.plainDraws;
        return;
    }
    mvrps::Info info;
    {
        ID3D11PixelShader* ps = DrawPs(c);
        hookprof::SubScope prof(hookprof::SPsInfo);
        info = mvrps::InfoOfRt(ps);
    }
    if (info.slotClash) SlotClash("pixel shader", nullptr);
    // Its multisampled textures' size would be clamped to outer's in view 1 too (mvrps::kMsDimsSlot).
    if (info.msDims) PassFailed(p, "a PS that reads a multisampled texture's size draws in the forward pass");
    const bool psOk = info.kind == mvrps::Kind::Patched || info.kind == mvrps::Kind::NotNeeded;
    if (info.composite) CompositeDraw(c, info);
    if (p.other) {
        ++p.otherDraws;
        // Its screen inputs would be mapped at outer's size (PsRows): only a PS that reads none draws there.
        if (info.kind == mvrps::Kind::Patched) PassFailed(p, "a PS with screen inputs draws into a target of another size");
    }
    if (p.corner && p.vpScale != 1 && info.kind == mvrps::Kind::Patched && p.vsPatched)
        PassFailed(p, "a PS with screen inputs draws at a viewport of 1/2 or 1/4 of outer's size (corner layout)");
    if (info.kind == mvrps::Kind::Patched && p.vsPatched) {
        ++p.psPatchedDraws;
        ID3D11Buffer* mine = g_g.psRowsCb.Get();
        if (DrawCb3(c) != mine) {
            Internal in;
            c->PSSetConstantBuffers(mvrps::kCbSlot, 1, &mine);
            ++p.psCbRebinds;
            hookprof::Count(hookprof::CPsSlot3Rebind);
        }
        ID3D11ShaderResourceView* tex[mvrps::kTextures] = {};
        for (unsigned k = 0; k < mvrps::kTextures; ++k) {
            if (info.slot[k] == mvrps::kNoSlot) continue;
            ID3D11ShaderResourceView* g = DrawSrv(c, info.slot[k]);
            if (!g) continue;
            if (k == mvrps::kLiveTrack) {
                tex[k] = LiveTrackSrv(c, g);
            } else if (g == g_texIn[k]) {
                tex[k] = g_texOut[k];
            } else {
                bool held = false;
                tex[k] = CloneSrv(g, held);
                if (held) {
                    g_texIn[k] = g;
                    g_texOut[k] = tex[k];
                }
            }
            if (!tex[k]) ++p.srvMisses;
        }
        BindTex(c, 0, mvrps::kTextures, tex);
    }
    if (p.inst && !p.vsPatched) DropPsRows(c);
    if (!p.vsPatched)
        ++p.vsPlainDraws;
    else if (!psOk)
        ++(info.kind == mvrps::Kind::Original ? p.psOriginalDraws : p.psUnknownDraws);
    const NvU32 want = p.vsPatched && psOk ? 2 : 1;
    if (want != p.views && SetViews(c, want)) p.views = want;
    if (p.views == 2 && p.vpCheck) CheckPassViewport(c, "forward");  // B20 K5a
    if (p.diag) DiagDraw(c, "forward", (int)info.kind);
    ++p.draws;
    if (p.views != 2) ++p.plainDraws;
}

// B13: before each draw of the G-buffer pass with two views: a patched PS gets PS slot 3 (view 1's rows, the magic
// value) and outer's live track map in the focus window. One that also reads globalTexture0..4 gets the game's slot 3
// (no magic: view 1 draws it as before); the G-buffer pass has no focus copies of them (none in the capture, B2).
// With one view the patched PS draw as the original whatever slot 3 holds.
void GbufDraw(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    if (p.views != 2) {
        if (p.inst && p.gbufPsBound) DropPsRows(c);
        return;
    }
    mvrps::Info info;
    {
        ID3D11PixelShader* ps = DrawPs(c);
        hookprof::SubScope prof(hookprof::SPsInfo);
        info = mvrps::InfoOfRt(ps);
    }
    if (info.slotClash) SlotClash("pixel shader", nullptr);
    if (info.kind != mvrps::Kind::Patched) return;
    if (p.corner && p.vpScale != 1)
        PassFailed(p, "a PS with screen inputs draws at a viewport of 1/2 or 1/4 of outer's size (corner layout)");
    if (!p.gbufPsBound) {
        c->PSGetConstantBuffers(mvrps::kCbSlot, 1, &p.psSlot3);
        p.gbufPsBound = true;
    }
    bool screen = false;
    for (unsigned k = 0; k < mvrps::kLiveTrack; ++k) screen |= info.slot[k] != mvrps::kNoSlot;
    ID3D11Buffer* want = screen ? p.psSlot3 : g_g.psRowsCb.Get();
    if (DrawCb3(c) != want) {
        Internal in;
        c->PSSetConstantBuffers(mvrps::kCbSlot, 1, &want);
        ++p.psCbRebinds;
        hookprof::Count(hookprof::CPsSlot3Rebind);
    }
    if (screen) {
        ++p.gbufPsKept;
        return;
    }
    ++p.gbufPsDraws;
    ID3D11ShaderResourceView* map = nullptr;
    if (info.slot[mvrps::kLiveTrack] != mvrps::kNoSlot) {
        if (ID3D11ShaderResourceView* g = DrawSrv(c, info.slot[mvrps::kLiveTrack])) {
            map = LiveTrackSrv(c, g);
            if (!map) ++p.srvMisses;
        }
    }
    BindTex(c, mvrps::kLiveTrack, 1, &map);
}

// A constant buffer range the next draw reads (VS `slot` from its binding offset), read back at once (shot frame only:
// the read-back waits for the GPU). False: nothing bound. `how` says how it was read.
bool ReadVsCb(ID3D11DeviceContext* c, UINT slot, UINT bytes, float* out, UINT& off, UINT& size, const char*& how) {
    ID3D11Buffer* b = nullptr;
    UINT first = 0, num = 0;
    if (g_g.c1)
        g_g.c1->VSGetConstantBuffers1(slot, 1, &b, &first, &num);
    else
        c->VSGetConstantBuffers(slot, 1, &b);
    if (!b) return false;
    ComPtr<ID3D11Buffer> buf;
    buf.Attach(b);
    D3D11_BUFFER_DESC bd{};
    b->GetDesc(&bd);
    off = first * 16;
    size = bd.ByteWidth;
    memset(out, 0, bytes);
    bool got = false;
    auto readBack = [&](UINT stSize, bool part) {
        D3D11_BUFFER_DESC sd{};
        sd.ByteWidth = stSize;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Buffer> st;
        if (FAILED(g_g.dev->CreateBuffer(&sd, nullptr, &st))) return;
        {
            Internal in;
            if (part) {
                const D3D11_BOX box{off, 0, 0, off + bytes, 1, 1};
                c->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, b, 0, &box);
            } else {
                c->CopyResource(st.Get(), b);
            }
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(c->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
        memcpy(out, (const uint8_t*)m.pData + (part ? 0 : off), bytes);
        c->Unmap(st.Get(), 0);
        for (UINT i = 0; i < bytes / 4; ++i) got |= out[i] != 0;
    };
    if (off + bytes <= bd.ByteWidth) {
        readBack((bytes + 255) & ~255u, true);
        how = got ? "part" : "part (all zero)";
        if (!got && bd.ByteWidth <= (256u << 20)) {
            readBack(bd.ByteWidth, false);
            how = got ? "whole buffer" : "whole buffer (all zero)";
        }
    } else {
        how = "out of range";
    }
    return true;
}

// Row-major 4 x 4 inverse (Gauss-Jordan with pivoting); false when singular.
bool Inverse4(const double m[16], double inv[16]) {
    double a[4][8];
    for (int r = 0; r < 4; ++r)
        for (int col = 0; col < 8; ++col) a[r][col] = col < 4 ? m[r * 4 + col] : (col - 4 == r ? 1.0 : 0.0);
    for (int col = 0; col < 4; ++col) {
        int piv = col;
        for (int r = col + 1; r < 4; ++r)
            if (std::fabs(a[r][col]) > std::fabs(a[piv][col])) piv = r;
        if (std::fabs(a[piv][col]) < 1e-12) return false;
        if (piv != col)
            for (int k = 0; k < 8; ++k) std::swap(a[piv][k], a[col][k]);
        const double d = a[col][col];
        for (int k = 0; k < 8; ++k) a[col][k] /= d;
        for (int r = 0; r < 4; ++r) {
            if (r == col) continue;
            const double f = a[r][col];
            for (int k = 0; k < 8; ++k) a[r][k] -= f * a[col][k];
        }
    }
    for (int r = 0; r < 4; ++r)
        for (int col = 0; col < 4; ++col) inv[r * 4 + col] = a[r][col + 4];
    return true;
}

std::string Mat(const float* m) {
    char b[200];
    snprintf(b, sizeof(b), "[%.6f %.6f %.6f %.6f] [%.6f %.6f %.6f %.6f] [%.6f %.6f %.6f %.6f] [%.6f %.6f %.6f %.6f]", m[0],
             m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
    return b;
}

// COMMON_BUFFER1 (VS slot 13, per draw; capture B2): worldViewProj at byte 0, worldView at 144.
constexpr UINT kObjSlot = 13, kObjBytes = 464, kObjWvp = 0, kObjWv = 144;
constexpr UINT kCamView = 0, kCamPos = 736;

// The camera constants the next draw reads (VS slot 12) and its object constants (slot 13: the projection the vertices
// really get, worldView^-1 * worldViewProj in the row-vector convention), logged once per probed task.
void ProbeCamera(ID3D11DeviceContext* c) {
    float v[kCamBytes / 4];
    UINT off = 0, size = 0;
    const char* how = "none";
    if (!ReadVsCb(c, kCamSlot, kCamBytes, v, off, size, how)) return;  // the next draw then
    g_probe.done = true;
    const float* pm = v + kCamProj / 4;
    const float* ssd = v + kCamSsd / 4;
    const float* vpd = v + kCamVpd / 4;
    const float* cj = v + kCamJitter / 4;
    float fj[2] = {};
    const bool known = FrameJitter(fj);
    const Pass& p = g_p;
    Log("MVR jitter probe (frame %llu): %s %s, VS slot 12 at byte %u of %u (%s): projMatrix %s; cameraJitter (%.6f, %.6f, "
        "%.6f, %.6f); screenSpaceDimensions (%.6f, %.6f, %.8f, %.8f); viewportPixelDimensions (%.1f, %.1f, %.1f, %.1f); "
        "the engine's offset now %s (%.4f, %.4f); MVR pass %s (M jitter %s (%.4f, %.4f), rows x [%.6f %.6f], y "
        "[%.6f %.6f])",
        (unsigned long long)g_frame, kGroupName[g_probe.group], g_probe.name, off, size, how, Mat(pm).c_str(), cj[0],
        cj[1], cj[2], cj[3], ssd[0], ssd[1], ssd[2], ssd[3], vpd[0], vpd[1], vpd[2], vpd[3], known ? "known" : "UNKNOWN",
        fj[0], fj[1], t_pass ? (p.forward ? "forward" : "G-buffer") : "none", p.jitterKnown ? "moved" : "not moved",
        p.jit[0], p.jit[1], p.rows[0][0], p.rows[0][3], p.rows[1][1], p.rows[1][3]);
    const float* view = v + kCamView / 4;
    const float* pos = v + kCamPos / 4;
    float o[kObjBytes / 4];
    UINT ooff = 0, osize = 0;
    const char* ohow = "none";
    if (!ReadVsCb(c, kObjSlot, kObjBytes, o, ooff, osize, ohow)) {
        Log("MVR jitter probe (frame %llu): %s %s: view %s, worldCameraPos (%.6f, %.6f, %.6f); no VS slot 13",
            (unsigned long long)g_frame, kGroupName[g_probe.group], g_probe.name, Mat(view).c_str(), pos[0], pos[1],
            pos[2]);
        return;
    }
    const float* wvp = o + kObjWvp / 4;
    const float* wv = o + kObjWv / 4;
    double dwv[16], inv[16];
    for (int i = 0; i < 16; ++i) dwv[i] = wv[i];
    float peff[16] = {};
    const bool inverted = Inverse4(dwv, inv);
    if (inverted)
        for (int r = 0; r < 4; ++r)
            for (int col = 0; col < 4; ++col) {
                double sum = 0;
                for (int k = 0; k < 4; ++k) sum += inv[r * 4 + k] * wvp[k * 4 + col];
                peff[r * 4 + col] = (float)sum;
            }
    Log("MVR jitter probe (frame %llu): %s %s: view %s; worldCameraPos (%.6f, %.6f, %.6f); first draw's VS slot 13 at byte "
        "%u of %u (%s): worldViewProj %s; worldView %s; their projection worldView^-1 * worldViewProj %s%s",
        (unsigned long long)g_frame, kGroupName[g_probe.group], g_probe.name, Mat(view).c_str(), pos[0], pos[1], pos[2],
        ooff, osize, ohow, Mat(wvp).c_str(), Mat(wv).c_str(), Mat(peff).c_str(), inverted ? "" : " (worldView SINGULAR)");
}

// Slot 3 back to the game's binding.
void RestoreSlot3(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    Internal in;
    if (g_g.c1 && p.slot3 && p.slot3Num)
        g_g.c1->VSSetConstantBuffers1(mvrvs::kCbSlot, 1, &p.slot3, &p.slot3First, &p.slot3Num);
    else
        c->VSSetConstantBuffers(mvrvs::kCbSlot, 1, &p.slot3);
}

// B15: the corner of slice 1 goes straight into focus's clone of `orig` (no stash copy) when nothing reads that clone
// before the focus group would have got the stash: for eye L always (its clones are focus L's, and outer R's pass writes
// only focus R's twins or its stash); for eye R only into focus R's twin (a shared clone still holds eye L's G-buffer for
// focus L's group). Not in a shot frame or a diagnosis mode, which read the stash.
bool DirectOk(int eye, ID3D11Resource* orig) {
    if (!g_directOn || g_mode != Mode::Skip || g_shot.armed || g_early == 5) return false;
    if (eye == 0) return true;
    return !g_cloneFn && clones::HasTwin(EngineOf(orig));  // B20 K4: outer's clone in the corner layout
}

// The corner of view 1's slice `vs` of copy `cp` straight into focus's clone (B20 K5b: into its slice `fs` of the
// engine's array; 0: a texture of its own) (true) or nothing written (false).
bool ExtractDirect(ID3D11DeviceContext* c, Copy& cp, ID3D11Texture2D* clone, NvU32 vs, int fs) {
    Pass& p = g_p;
    clones::RawScope raw;  // outer's group: the bind fix would put the original in place of focus's clone
    if (cp.depth) {
        if (!cp.depthSrv) return false;
        DXGI_FORMAT dsvF, srvF;
        DepthFormats(cp.desc.Format, dsvF, srvF);
        if (dsvF == DXGI_FORMAT_UNKNOWN) return false;
        D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = dsvF;
        dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        auto* dsv = static_cast<ID3D11DepthStencilView*>(CloneViewOf(clone, 1, &dv, sizeof(dv)));
        if (!dsv || fs) return false;
        DepthPass(c, cp.depthSrv.Get(), dsv, p.fw, p.fh, DepthBias(), DepthSlope(), DepthDilate(), nullptr, vs);
        return true;
    }
    const D3D11_BOX box{0, 0, 0, p.fw, p.fh, 1};
    Internal in;
    c->CopySubresourceRegion(clone, fs ? D3D11CalcSubresource(0, (UINT)fs, 1) : 0, 0, 0, 0, cp.arr.Get(),
                             D3D11CalcSubresource(0, vs, cp.desc.MipLevels), &box);
    return true;
}

// The corners of slice 1 of the outer-size copies into the eye's stash (or straight into focus's clones, B15).
void Extract(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    Stash& s = g_stash[p.eye];
    s.n = 0;
    for (Copy& cp : g_copies) {
        if (!cp.used || cp.tw != p.w || cp.th != p.h) continue;
        if (s.n >= kMaxTargets) return PassFailed(p, "more than 4 outer-size targets");
        if (cp.desc.SampleDesc.Count > 1) return PassFailed(p, "a multisampled target");
        ID3D11Texture2D* clone = FocusTarget(cp.orig);
        if (!clone) return PassFailed(p, "a target without a focus clone");
        D3D11_TEXTURE2D_DESC cd{};
        clone->GetDesc(&cd);
        // B20 K5b: view 1 drew into slice `vs`; focus's clone may be slice `fs` of the engine's array (its corner in
        // focus's size).
        const NvU32 vs = SliceFor(cp);
        uint32_t sw = 0, sh = 0;
        const int fs = FocusSliceOf(cp.orig, p.eye, &sw, &sh);
        if (fs) {
            if (cd.ArraySize <= (UINT)fs || cd.MipLevels != 1) return PassFailed(p, "a focus slice clone outside its array");
            cd.Width = sw;
            cd.Height = sh;
            cd.ArraySize = 1;
            cd.MiscFlags = 0;
        }
        if (cd.Width != p.fw || cd.Height != p.fh || cd.Format != cp.desc.Format || cd.ArraySize != 1 ||
            cd.SampleDesc.Count != 1)
            return PassFailed(p, "a focus clone of another size or format");
        StashG& g = s.g[s.n];
        if (g.tex && !SameLayout(g.desc, cd)) g = StashG{};
        g.orig = cp.orig;
        g.desc = cd;
        g.depth = cp.depth;
        g.direct = false;
        if (fs && cp.fslice && fs == (int)vs && cp.arr.Get() == clone) {
            // B20 K5b: focus reads view 1's corner where the pass drew it (nothing to write). Not in a shot frame or a
            // diagnosis mode (they read the stash), nor for focus R before its twin (its view 1 is in slice 2, focus R
            // shares slice 1): through the stash, and Fill copies it into focus's slice.
            if (DirectOk(p.eye, cp.orig)) {
                g.direct = true;
                ++g_st.sliceDirect[p.eye];
                ++g_tot.sliceDirect[p.eye];
                ++g_test.sliceDirect;
            }
        } else if (DirectOk(p.eye, cp.orig)) {
            g.direct = ExtractDirect(c, cp, clone, vs, fs);
            if (!g.direct) {
                ++g_st.directFails;
                ++g_tot.directFails;
            }
        }
        if (g.direct) {
            ++g_st.direct[p.eye];
            ++g_tot.direct[p.eye];
            ++g_test.direct;
            ++s.n;
            continue;
        }
        if (!g.tex) {
            D3D11_TEXTURE2D_DESC sd = cd;
            sd.MiscFlags &= ~(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
                              D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_GDI_COMPATIBLE);
            if (FAILED(g_g.dev->CreateTexture2D(&sd, nullptr, &g.tex))) {
                g = StashG{};
                return PassFailed(p, "stash texture");
            }
            if (g.depth) {
                DXGI_FORMAT dsvF, srvF;
                DepthFormats(cd.Format, dsvF, srvF);
                D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
                dv.Format = dsvF;
                dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
                if (dsvF == DXGI_FORMAT_UNKNOWN || FAILED(g_g.dev->CreateDepthStencilView(g.tex.Get(), &dv, &g.dsv))) {
                    g = StashG{};
                    return PassFailed(p, "stash depth view");
                }
            }
        }
        if (g.depth) {
            if (!cp.depthSrv) return PassFailed(p, "the depth format has no shader view");
            DepthPass(c, cp.depthSrv.Get(), g.dsv.Get(), p.fw, p.fh, DepthBias(), DepthSlope(), DepthDilate(), nullptr,
                      vs);
        } else {
            const D3D11_BOX box{0, 0, 0, p.fw, p.fh, 1};
            Internal in;
            clones::RawScope raw;  // outer's group: the engine's array (B20 K5b) would be read as outer's clone
            c->CopySubresourceRegion(g.tex.Get(), 0, 0, 0, 0, cp.arr.Get(),
                                     D3D11CalcSubresource(0, vs, cp.desc.MipLevels), &box);
        }
        ++g_st.viaStash[p.eye];
        ++g_tot.viaStash[p.eye];
        ++s.n;
    }
    if (!s.n) PassFailed(p, "no outer-size target");
}

// The forward pass's corners of slice 1 for the comparison (not into focus's clones): colors by copy, the depth as MVR
// drew it.
void ExtractForward(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    g_fwdN = 0;
    for (Copy& cp : g_copies) {
        if (!cp.used || !cp.filled || cp.tw != p.w || cp.th != p.h) continue;
        if (g_fwdN >= kMaxTargets) return PassFailed(p, "more than 4 outer-size forward targets");
        if (cp.desc.SampleDesc.Count > 1)
            return PassFailed(p, "a multisampled forward target (the test compares single-sample targets)");
        D3D11_TEXTURE2D_DESC cd = cp.desc;
        cd.Width = p.fw;
        cd.Height = p.fh;
        cd.MipLevels = 1;
        cd.ArraySize = 1;
        cd.MiscFlags = 0;
        cd.BindFlags = cp.depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_SHADER_RESOURCE;
        StashG& g = g_fwd[g_fwdN];
        if (!g.tex || !SameLayout(g.desc, cd)) {
            g = StashG{};
            if (FAILED(g_g.dev->CreateTexture2D(&cd, nullptr, &g.tex))) return PassFailed(p, "forward stash texture");
            g.desc = cd;
            g.depth = cp.depth;
            if (g.depth) {
                DXGI_FORMAT dsvF, srvF;
                DepthFormats(cd.Format, dsvF, srvF);
                D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
                dv.Format = dsvF;
                dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
                if (dsvF == DXGI_FORMAT_UNKNOWN || FAILED(g_g.dev->CreateDepthStencilView(g.tex.Get(), &dv, &g.dsv))) {
                    g = StashG{};
                    return PassFailed(p, "forward stash depth view");
                }
            }
        }
        g.orig = cp.orig;
        if (g.depth) {
            if (!cp.depthSrv) return PassFailed(p, "the forward depth format has no shader view");
            DepthPass(c, cp.depthSrv.Get(), g.dsv.Get(), p.fw, p.fh, 0, 0.0f, false);
        } else {
            const D3D11_BOX box{0, 0, 0, p.fw, p.fh, 1};
            Internal in;
            c->CopySubresourceRegion(g.tex.Get(), 0, 0, 0, 0, cp.arr.Get(),
                                     D3D11CalcSubresource(0, 1, cp.desc.MipLevels), &box);
        }
        ++g_fwdN;
    }
    if (!g_fwdN) PassFailed(p, "no outer-size forward target");
}

void ExtractForward(ID3D11DeviceContext* c);

// The forward pass's PS slot 3 back to the game's binding, t21..t25 empty.
void RestorePsSlots(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    Internal in;
    clones::RawScope raw;
    c->PSSetConstantBuffers(mvrps::kCbSlot, 1, &p.psSlot3);
    ID3D11ShaderResourceView* none[mvrps::kTextures] = {};
    c->PSSetShaderResources(mvrps::kTexBase, mvrps::kTextures, none);
}

// Mode 3 in the corner layout: the conservative copy of slice 0's corner (outer's forward depth) for outer's velocity
// pass (g_velOut, OuterVelocityDsv). On failure that pass tests against the exact depth (no copy this frame).
// Of outer R's image in slice `slice` into g_velRight instead when `own` (its own depth, which its group binds) is given.
void OuterVelocityDepth(ID3D11DeviceContext* c, const Copy& cp, ID3D11Resource* own = nullptr, UINT slice = 0) {
    VelDepth* slot = VelSlot(own ? g_velRight : g_velOut, own ? own : cp.orig);
    if (!slot) return;
    VelDepth& v = *slot;
    v.frame = 0;
    D3D11_TEXTURE2D_DESC d = cp.desc, have{};
    d.ArraySize = 1;
    d.MipLevels = 1;
    d.MiscFlags &= ~(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
                     D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_GDI_COMPATIBLE |
                     D3D11_RESOURCE_MISC_TEXTURECUBE);
    if (v.tex) v.tex->GetDesc(&have);
    if (!v.tex || !SameLayout(have, d)) {
        v.tex.Reset();
        if (FAILED(g_g.dev->CreateTexture2D(&d, nullptr, &v.tex))) return;
    }
    DXGI_FORMAT dsvF, srvF;
    DepthFormats(d.Format, dsvF, srvF);
    D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = dsvF;
    dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    auto* dsv = dsvF == DXGI_FORMAT_UNKNOWN ? nullptr
                                            : (ID3D11DepthStencilView*)CloneViewOf(v.tex.Get(), 1, &dv, sizeof(dv));
    if (!dsv) return;
    DepthPass(c, cp.depthSrv.Get(), dsv, cp.desc.Width, cp.desc.Height, DepthBias(), DepthSlope(), DepthDilate(),
              nullptr, slice, DepthMetres());
    v.orig = own ? own : cp.orig;
    v.frame = g_frame;
    ++g_fs.outerVelCopies;
    ++g_ftot.outerVelCopies;
}

void SetPassViewport(ID3D11DeviceContext* c, bool slices);
void DropViewport1(ID3D11DeviceContext* c);

// The game's state as before the MVR part: its viewport, one view, its slot 3 and PS slots, its targets (rebind).
// Each step can run again (a fault's recovery after a part of it ran).
void RestoreGame(ID3D11DeviceContext* c, bool rebind) {
    Pass& p = g_p;
    const bool four = p.four != 0;
    if (four) FourLeave(c);
    if (p.corner && !four) SetPassViewport(c, false);  // B20 K2: the engine's viewport at outer's size again
    t_pass = false;
    samplers::EndFocusPart(c);
    if (p.views != 1) SetViews(c, 1);
    p.views = 1;
    if (p.inst) DropViewport1(c);
    RestoreSlot3(c);
    if (p.forward || p.gbufPsBound) RestorePsSlots(c);
    if (rebind) {
        ID3D11RenderTargetView* rt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ID3D11DepthStencilView* ds = nullptr;
        c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, &ds);
        ID3D11RenderTargetView* back[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            back[i] = static_cast<ID3D11RenderTargetView*>(OrigView(rt[i]));
        {
            Internal in;
            c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, back,
                                  static_cast<ID3D11DepthStencilView*>(OrigView(ds)));
        }
        for (ID3D11RenderTargetView* v : rt)
            if (v) v->Release();
        if (ds) ds->Release();
    }
}

int g_testFaults = 0;  // the smoke's: faults raised in a live forward pass's end before the game's state is back

// End of the MVR part: MVR off, slot 3 back, the game's views bound again (rebind; at a tail bind the game binds its
// own next), slice 0 into the game's targets, slice 1's corners into the stash. The rest of the task runs plain.
void EndMvr(ID3D11DeviceContext* c, bool rebind) {
    Pass& p = g_p;
    t_step = "the flush of pending copies";
    p.fourMain = p.four && !p.failed;
    // Bound but not drawn: slice 0 goes back, the corner out (B12).
    if (p.forward && !p.four) FlushPending(c, FillReason::End);
    t_step = "the game's state back";
    if (p.live && g_testFaults > 0) {
        --g_testFaults;
        *(volatile int*)nullptr = 0;
    }
    RestoreGame(c, rebind);
    t_step = "the copy back of slice 0";
    // GPU spans (gpu.h) of the G-buffer pass and O3; the forward pass's parts are B9d's.
    const bool spans = (!p.forward || p.fwdT) && p.eye >= 0 && p.eye <= 1;
    const gpu::Span backSpan = p.fwdT ? (p.eye ? gpu::O3BackR : gpu::O3BackL) : (p.eye ? gpu::CopyBackR : gpu::CopyBackL);
    if (spans && p.fwdT) gpu::SpanEnd(p.eye ? gpu::O3MvrR : gpu::O3MvrL);
    if (spans) gpu::SpanBegin(backSpan);
    {
        Internal in;
        clones::RawScope raw;  // outer's group: the engine's array (B20 K5b) would be read as outer's clone
        for (Copy& cp : g_copies) {
            if (!cp.used || (cp.family && cp.pending && !cp.filled)) continue;  // the latter: bound, not drawn
            if (cp.native) {  // B17: slice 0 is the game's texture
                ++p.nativeUsed;
                continue;
            }
            if (p.fwdT && cp.depth && g_fwdT == 2 && !p.depthWritten) {  // O3: view 0 wrote no depth or stencil
                ++p.backSkips;
                continue;
            }
            if (cp.aw != cp.desc.Width || cp.ah != cp.desc.Height) {  // B20 K2: slice 0's corner into outer's clone
                if (cp.depth) {
                    if (!cp.backDsv || !cp.depthSrv) {
                        PassFailed(p, "outer's depth could not go back (no depth view)");
                        continue;
                    }
                    // View 0 through M_0 rounds like view 1 (sub-pixel snapping): after the G-buffer pass outer's later
                    // passes test their own geometry against it, so it is made conservative as focus's stash
                    // (mvr_depth_*). B20 K4: after the forward pass as focus's forward depth (mvr_forward_depth: as
                    // drawn by default; a farther depth thins out the crowd in the stands, B9d run 3, and in the game
                    // outer's stands changed with K4's conservative copy). Mode 3: outer's velocity pass gets a
                    // conservative copy (g_velOut).
                    // By instancing view 0 is drawn as the game draws it: exact. So are the four views but by MVR.
                    // O3: slice 0 came in from outer's clone as CPhase3Render's pass left it: back as it is.
                    const bool fwd = p.forward, exact = p.inst || (fwd && p.fourMain && !p.fourPairs),
                               stash = !exact && (!fwd || (!p.fwdT && g_fwdDepth == 2)), bias = !exact && (stash || (!p.fwdT && g_fwdDepth == 1));
                    DepthPass(c, cp.depthSrv.Get(), cp.backDsv.Get(), cp.desc.Width, cp.desc.Height,
                              bias ? DepthBias() : 0u, stash ? DepthSlope() : 0.0f, stash && DepthDilate(), nullptr, cp.base);
                    if (fwd && g_fwdDepth == 3 && Cfg().mvrOuterVelCons && !cp.other && !exact) OuterVelocityDepth(c, cp, cp.base ? cp.orig : nullptr, cp.base);
                } else {
                    BackColor(c, cp);
                }
                ++p.copiedBack;
                continue;
            }
            for (UINT m = 0; m < cp.desc.MipLevels; ++m)
                c->CopySubresourceRegion(cp.orig, D3D11CalcSubresource(m, 0, cp.desc.MipLevels), 0, 0, 0, cp.arr.Get(),
                                         D3D11CalcSubresource(m, cp.base, cp.desc.MipLevels), nullptr);
            ++p.copiedBack;
        }
    }
    for (Stats* st : {&g_st, &g_tot}) {
        if (!p.lt) {  // the live track pass counts its own (LtEnd)
            st->nativeT[p.forward] += p.nativeUsed;
            st->copiedT[p.forward] += p.copiedBack;
        }
        st->instPasses[p.forward] += p.inst;
        st->viewDraws[p.forward] += p.viewDraws;
        st->twinDraws[p.forward] += p.twinDraws;
        st->keyOffDraws[p.forward] += p.keyOffDraws;
        st->lostDraws[p.forward] += p.lostDraws;
    }
    if (spans) gpu::SpanEnd(backSpan);
    t_step = "the extract of slice 1";
    p.part = PartTail;
    if (FourWatching() && !p.four && !p.family) FourWatchTargets();
    if (p.mapFailures) PassFailed(p, "a target could not be mapped to a copy");
    if (p.viewsFailures) PassFailed(p, "SetMultiViewMode failed");
    if (p.cbGame) PassFailed(p, "the game bound VS slot 3");
    if (p.lostDraws) PassFailed(p, "an indirect draw (its instances cannot be doubled)");
    if (p.oddViewports) PassFailed(p, "a viewport of another size in the corner layout");
    if (!p.failed) {
        if (p.forward) {
            // The live passes write focus's clones at the task's end (LiveEnd, LtEnd).
            if (!p.live && !p.lt) ExtractForward(c);
        } else {
            gpu::SpanBegin(p.eye ? gpu::ExtractR : gpu::ExtractL);
            Extract(c);
            gpu::SpanEnd(p.eye ? gpu::ExtractR : gpu::ExtractL);
            if (p.fourMain) FourKeep(c);
        }
    }
}

// A bind in the tail: its targets are the masks (an outer-size one again is drawn without view 1: no stash).
// "WxH fN" of a view's texture (and its view format), for the tail log.
std::string ViewText(ID3D11View* v) {
    if (!v) return "-";
    ComPtr<ID3D11Resource> res;
    v->GetResource(&res);
    bool ok = false;
    const D3D11_TEXTURE2D_DESC d = DescOf(res.Get(), &ok);
    if (!ok) return "?";
    char b[64];
    snprintf(b, sizeof(b), "%ux%u f%d%s", d.Width, d.Height, (int)d.Format, d.SampleDesc.Count > 1 ? " ms" : "");
    return b;
}

void NoteTail(UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    Pass& p = g_p;
    ++p.tailBinds;
    if (p.tailSeq.size() < 1500) {
        std::string t = p.tailSeq.empty() ? "" : " (" + std::to_string(p.tailDraws) + " draws); ";
        t += "rt";
        for (UINT i = 0; i < n && rtv; ++i)
            if (rtv[i]) t += " " + ViewText(rtv[i]);
        t += " ds " + ViewText(dsv);
        p.tailSeq += t;
    }
    p.tailDraws = 0;
    p.lateBound = false;
    if (dsv && OuterSize(dsv)) {
        ++p.lateBinds;
        p.lateBound = true;
    }
    for (UINT i = 0; i < n && rtv; ++i) {
        if (!rtv[i]) continue;
        if (OuterSize(rtv[i])) {
            ++p.lateBinds;
            p.lateBound = true;
            continue;
        }
        ComPtr<ID3D11Resource> res;
        rtv[i]->GetResource(&res);
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        rtv[i]->GetDesc(&d);
        if (d.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || d.Texture2D.MipSlice != 0) continue;
        bool seen = false;
        for (const auto& m : p.masks) seen |= m.first == res.Get();
        if (!seen && p.masks.size() < kMaxMasks) p.masks.push_back({res.Get(), d.Format});
    }
}

// The resource behind the depth view, else the first color view (null: nothing).
ComPtr<ID3D11Resource> MainOf(UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    ComPtr<ID3D11Resource> r;
    if (dsv) {
        dsv->GetResource(&r);
        return r;
    }
    for (UINT i = 0; i < n && rtv; ++i)
        if (rtv[i]) {
            rtv[i]->GetResource(&r);
            break;
        }
    return r;
}

void NoteLayout(ID3D11DeviceContext* c);  // below

// Outer's CLiveTrackRender with MVR: why it cannot start on its first target `md` (null: it can). View 1 draws focus's
// map at its size (LtViewSize) in slice 1, so outer's map must be at least that large: with DLSS SR (outer's map at its
// render size) or outer in its own clones the early run draws focus's map, as a stretched window of outer's map gives
// blocks on the track.
const char* LtStartWhy(ID3D11Resource* main, const D3D11_TEXTURE2D_DESC& md, bool ok, const Win& win) {
    if (!ok) return "no 2D target in outer's live track pass";
    if ((md.ArraySize != 1 && !(md.ArraySize >= 3 && IsNative(main))) || md.SampleDesc.Count != 1)
        return "the map's first target is an array or multisampled";
    if (g_ltOuters) return nullptr;  // view 1 is outer R at outer's own size
    if (SrScene()) return "DLSS SR (outer's map at its render size)";
    if (OuterCloned()) return "outer smaller than the game's size";
    if (win.w && (md.Width != win.w || md.Height != win.h)) return "the map's first target is not at the game's size";
    if (!g_sz.fw || !g_sz.fh) return "no focus view size";
    if (g_sz.fw > md.Width || g_sz.fh > md.Height) return "focus's view larger than outer's map";
    return nullptr;
}

// The size view 1 draws focus's map at: outer's map's (the whole slice 1) when focus's clone of `main` is that large
// (focus's map at the game's size, clones::SetLiveTrackFull, or focus at the game's size), else focus's view size in
// the corner of slice 1.
void LtViewSize(ID3D11Resource* main, const D3D11_TEXTURE2D_DESC& md, UINT& w, UINT& h) {
    D3D11_TEXTURE2D_DESC fd{};
    if (ID3D11Texture2D* f = FocusViewTarget(main)) f->GetDesc(&fd);
    const bool full = fd.Width == md.Width && fd.Height == md.Height;
    w = full ? md.Width : g_sz.fw;
    h = full ? md.Height : g_sz.fh;
}

// The MVR part of outer's pass starts on `main` (the depth of the first targets): null, or why the pass runs plain.
// The caller binds the targets after it, through the detour.
const char* StartMvr(ID3D11DeviceContext* c, ID3D11Resource* main, int e, uint8_t* task, double t0, bool forward,
                     bool live, bool lt = false) {
    Pass& p = g_p;
    const bool transparent = p.part == PartWait && p.fwdT;
    if (g_keep.armed) {  // O3 keep: another MVR pass may write the copies
        for (KeepStats* st : {&g_ks, &g_kstot}) ++st->lost[KeepLostPass];
        g_keep = FwdKeep{};
    }
    const Win& win = g_win[e];
    bool ok = false;
    // B20 K5: an outer slice array (the multisampled forward depth in the corner layout) at outer's corner size.
    const D3D11_TEXTURE2D_DESC md = SeenDescOf(main, &ok);
    // B20 K2: outer smaller than the game's size draws into its clones; with [debug] mvr_corner its G-buffer pass runs
    // in the corner layout (focus's targets: its clones or, at the game's size, the engine's textures).
    // S2.2: with DLSS SR outer's scene clones at its render size, focus's scene clones.
    const Sizes cur = Cur();
    const bool outerSize = ok && OuterCloned() && md.Width == cur.ow && md.Height == cur.oh;
    const bool outerSlice = outerSize && md.ArraySize >= 3 && IsNative(main);
    // B20 K4: the forward pass from outer too (its targets outer's clones, focus's its targets as the G-buffer pass's).
    const bool corner = outerSize && Cfg().mvrCorner && !(lt && g_ltOuters);
    ID3D11Texture2D* clone = !ok ? nullptr : corner ? FocusTarget(main) : FocusClone(main);
    D3D11_TEXTURE2D_DESC cd{};
    if (clone) clone->GetDesc(&cd);
    uint32_t sw = 0, sh = 0;  // B12 step 5: a slice clone has focus's size, not its array's
    if (clone && forward && FocusSliceOf(main, e, &sw, &sh)) {
        cd.Width = sw;
        cd.Height = sh;
    }
    // B12: the forward pass may be multisampled (MSAA in the game: its targets go in and out sample by sample); the
    // G-buffer pass's corners are copied as single-sample textures.
    const char* why = lt  ? LtStartWhy(main, md, ok, win)
                      : !ok ? "no 2D target in outer's pass"
                      : outerSize && !corner ? "outer smaller than focus ([debug] mvr_corner=0)"
                      // B20 K5: D3D11 copies no part of a multisampled texture, so outer's clones must be slice 0 of
                      // three-slice arrays first (WantCornerMs, made at the next frame start)
                      : corner && forward && md.SampleDesc.Count != 1 && !outerSlice
                          ? (g_nativeOn && g_msSlices
                                 ? "a multisampled forward pass in the corner layout before its three-slice arrays"
                                 : "a multisampled forward pass in the corner layout without three-slice arrays "
                                   "(mvr_native_targets or mvr_ms_slices off)")
                      : !corner && win.w && (md.Width != win.w || md.Height != win.h)
                          ? "the first target of outer's pass is not at the game's size"
                      : md.ArraySize != 1 && !((md.ArraySize == 2 || md.ArraySize == 4 || (forward && md.ArraySize == 3)) &&
                                               IsNative(main))
                          ? "outer's depth is an array"
                      : md.SampleDesc.Count != 1 && !forward                       ? "outer's depth is multisampled"
                      : !clone                                         ? "no focus clone of outer's depth"
                      : cd.SampleDesc.Count != md.SampleDesc.Count || cd.SampleDesc.Quality != md.SampleDesc.Quality
                          ? "focus's depth clone has another sample count"
                      : !corner && (cd.Width > md.Width || cd.Height > md.Height) ? "focus clones larger than outer"
                      : corner && (cd.Width != cur.fw || cd.Height != cur.fh)
                          ? (SrScene() ? "focus's target is not at focus's render size (DLSS SR)"
                                       : "focus's target is not at focus's size")
                                                                       : nullptr;
    if (why) {
        if (corner && forward && md.SampleDesc.Count != 1 && !outerSlice) WantCornerMs(main);  // the callers: the colors
        return why;
    }
    if (lt && g_ltOuters)
        cd = md;
    else if (lt)  // view 1 at the size of focus's map (its depth may have no clone: the map's colors are what focus reads)
        LtViewSize(main, md, cd.Width, cd.Height);
    p = Pass{};
    p.part = PartMvr;
    p.eye = e;
    p.task = task;
    p.w = md.Width;
    p.h = md.Height;
    p.fw = cd.Width;
    p.fh = cd.Height;
    p.corner = corner;
    p.sr = SrScene();
    p.inst = g_g.api == mvrvs::Api::Instanced;
    p.vpCheck = p.inst;
    p.sw = corner ? std::max(md.Width, cd.Width) : md.Width;
    p.sh = corner ? std::max(md.Height, cd.Height) : md.Height;
    p.t0 = t0;
    p.forward = forward;
    p.live = live;
    p.lt = lt;
    if (live) g_otherClears.clear();
    for (Copy& cp : g_copies) cp.used = cp.filled = cp.pending = cp.other = false;
    {
        Internal in;
        if (g_g.c1)
            g_g.c1->VSGetConstantBuffers1(mvrvs::kCbSlot, 1, &p.slot3, &p.slot3First, &p.slot3Num);
        else
            c->VSGetConstantBuffers(mvrvs::kCbSlot, 1, &p.slot3);
        ID3D11Buffer* cb = g_g.rowsCb.Get();
        c->VSSetConstantBuffers(mvrvs::kCbSlot, 1, &cb);
        if (forward) {
            c->PSGetConstantBuffers(mvrps::kCbSlot, 1, &p.psSlot3);
            ID3D11Buffer* pcb = g_g.psRowsCb.Get();
            c->PSSetConstantBuffers(mvrps::kCbSlot, 1, &pcb);
            g_srvClones.clear();
        }
    }
    ID3D11VertexShader* vs = nullptr;
    c->VSGetShader(&vs, nullptr, nullptr);
    const bool patched = mvrvs::IsPatched(vs);
    if (vs) vs->Release();
    p.vsPatched = patched;
    FillM(c);
    if (e == 0 && (lt || !forward || (live && !transparent && g_four_lit == g_frame)) && FourStarts(lt)) {
        t_pass = true;
        samplers::BeginFocusPart(!p.fourOuters, c);
        const char* four = FourBegin(c);
        if (!four) return nullptr;
        if (p.fourOuters) {  // nothing else to draw in this pass
            FourStop(four);
            RestoreGame(c, false);
            ReleasePassRefs(p);
            p = Pass{};
            return "";
        }
        FourStop(four);
        p.family = false;
        samplers::EndFocusPart(c);
        t_pass = false;
    }
    // The forward pass picks the views at each draw (its PS counts too).
    if (!forward && patched && SetViews(c, 2)) p.views = 2;
    t_pass = true;
    samplers::BeginFocusPart(true, c);  // both views read textures through one set of samplers: one mip bias for both
    if (p.inst) {
        NoteLayout(c);
        SetPassViewport(c, true);
    } else if (corner) {  // B20 K2: the slices' viewport while a patched VS draws
        p.vpOuter = !patched;
        if (patched) SetPassViewport(c, true);
    }
    DiagStart(p);  // B20 K5a
    return nullptr;
}

// B20 K2: the bound viewports at outer's size (top left 0, 0) become the slices' (slices) or back. Through the clones'
// hook, which notes the engine's request (MapViewports leaves it as it is now).
void SetPassViewport(ID3D11DeviceContext* c, bool slices) {
    Pass& p = g_p;
    if (p.inst) {  // view 0 keeps the game's: only its share of outer's size is noted
        if (!slices) return;
        p.vpCheck = true;
        D3D11_VIEWPORT v{};
        UINT one = 1;
        c->RSGetViewports(&one, &v);
        float k = 1;
        if (p.corner && one && MapScaled(v, p.w, p.h, p.w, p.h, &k)) p.vpScale = k;
        return;
    }
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT n = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    c->RSGetViewports(&n, vp);
    bool changed = false;
    for (UINT i = 0; i < n; ++i) {
        D3D11_VIEWPORT& v = vp[i];
        const D3D11_VIEWPORT was = v;
        float k = 1;
        const bool mapped = slices ? MapScaled(v, p.w, p.h, p.sw, p.sh, &k) : MapScaled(v, p.sw, p.sh, p.w, p.h, &k);
        if (!mapped) continue;
        if (i == 0) p.vpScale = slices ? k : 1;
        changed |= v.Width != was.Width || v.Height != was.Height;
    }
    p.vpCheck = true;
    if (!changed) return;
    Internal in;
    c->RSSetViewports(n, vp);
}

// By instancing, after the pass: viewport 0 alone, as the game sets it.
void DropViewport1(ID3D11DeviceContext* c) {
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT n = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    c->RSGetViewports(&n, vp);
    if (n < 2) return;
    Internal in;
    clones::RawScope raw;
    c->RSSetViewports(1, vp);
}

void LogViewportFix(const char* where, UINT n, const D3D11_VIEWPORT* vp);  // below

// By instancing, before a draw with two views once after each change that may move the viewports: viewport 0 is the
// game's, viewport 1 the same part of focus's corner. In the corner layout one left at the slices', the game's or outer's
// view size is set to outer's; a draw at another one gives no image of focus (the pass fails).
// Outer's viewport and focus's for the ones bound now (vp, n of them).
void ViewPair(ID3D11DeviceContext* c, const char* where, UINT n, const D3D11_VIEWPORT* vp, D3D11_VIEWPORT& v0,
              D3D11_VIEWPORT& v1) {
    Pass& p = g_p;
    v0 = v1 = vp[0];
    bool mapped = false;
    if (p.corner) {
        float k = 1;
        mapped = MapScaled(v1, p.w, p.h, p.fw, p.fh, &k);
        if (!mapped && (MapScaled(v0, p.sw, p.sh, p.w, p.h, &k) || (g_sz.gw && MapScaled(v0, g_sz.gw, g_sz.gh, p.w, p.h, &k)) ||
                        (g_sz.ow && MapScaled(v0, g_sz.ow, g_sz.oh, p.w, p.h, &k)))) {
            LogViewportFix(where, n, vp);
            v1 = v0;
            mapped = MapScaled(v1, p.w, p.h, p.fw, p.fh, &k);
        }
        if (!mapped) {
            ++p.oddViewports;
            Guard([&] { LogOddViewport(c, v0, nullptr); });
        }
        if (mapped) p.vpScale = k;
        if (p.other) {
            if (mapped && k == 1) {  // a full-size viewport would draw past the smaller target
                ++p.oddViewports;
                Guard([&] { LogOddViewport(c, v0, nullptr); });
            }
            v1.Width = (float)p.otherCw;
            v1.Height = (float)p.otherCh;
        }
    }
    if (!mapped) {  // focus's share of the viewport the game set
        const auto share = [](float v, double s) {
            const double x = v * s, whole = std::round(x);
            return (float)(std::fabs(x - whole) < 1e-3 ? whole : x);
        };
        v1.Width = share(v0.Width, p.otherA ? p.otherA : (double)p.fw / p.w);
        v1.Height = share(v0.Height, p.otherB ? p.otherB : (double)p.fh / p.h);
    }
}
void SetViewViewports(ID3D11DeviceContext* c, const char* where) {
    Pass& p = g_p;
    if (!p.vpCheck || p.paused) return;
    p.vpCheck = false;
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT n = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    c->RSGetViewports(&n, vp);
    if (!n) return;
    D3D11_VIEWPORT both[2];
    ViewPair(c, where, n, vp, both[0], both[1]);
    if (n == 2 && !memcmp(both, vp, sizeof(both))) return;
    Internal in;
    clones::RawScope raw;
    c->RSSetViewports(2, both);
}

// B20 K5a: before a draw with two views in the corner layout, once after each change that may move the viewport: the
// slices' viewport, else set (a viewport left at outer's size draws view 0 squeezed by M_0 and view 1 cut off).
std::string g_vpFixLog;
int g_vpFixLogs = 0;
void LogViewportFix(const char* where, UINT n, const D3D11_VIEWPORT* vp) {
    Pass& p = g_p;
    ++p.vpFixes;
    char b[256];
    snprintf(b, sizeof(b), "%s pass of outer %s at a %s draw: %u viewports, the first %.4f x %.4f at (%.1f, %.1f)",
             p.forward ? "forward" : "G-buffer", kEye[p.eye < 0 ? 0 : p.eye & 1], where, n, n ? vp[0].Width : 0.0f,
             n ? vp[0].Height : 0.0f, n ? vp[0].TopLeftX : 0.0f, n ? vp[0].TopLeftY : 0.0f);
    if (g_vpFixLogs < 12 && g_vpFixLog != b) {
        ++g_vpFixLogs;
        g_vpFixLog = b;
        const uint32_t w = p.inst ? p.w : p.sw, h = p.inst ? p.h : p.sh;
        Log("MVR G-buffer: B20 corner layout: the %s; set to the %s %u x %u (outer %u x %u)", b,
            p.inst ? "outer's" : "slices'", w, h, p.w, p.h);
    }
}
void CheckPassViewport(ID3D11DeviceContext* c, const char* where) {
    Pass& p = g_p;
    if (p.inst) return SetViewViewports(c, where);
    if (!p.vpCheck || !p.corner || p.vpOuter || p.paused) return;
    p.vpCheck = false;
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT n = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    c->RSGetViewports(&n, vp);
    if (n) {
        D3D11_VIEWPORT v = vp[0];
        float k = 1;
        if (MapScaled(v, p.sw, p.sh, p.sw, p.sh, &k) && v.Width == vp[0].Width && v.Height == vp[0].Height &&
            (!p.other || k != 1)) {
            p.vpScale = k;
            return;
        }
    }
    LogViewportFix(where, n, vp);
    if (p.other) {  // a target of another size: only its share maps (a full-slice viewport would draw past it)
        D3D11_VIEWPORT v = n ? vp[0] : D3D11_VIEWPORT{};
        float k = 1;
        if (n && MapScaled(v, p.w, p.h, p.sw, p.sh, &k) && k != 1) {
            p.vpScale = k;
            Internal in;
            clones::RawScope raw;
            vp[0] = v;
            c->RSSetViewports(n, vp);
        } else {
            ++p.oddViewports;
            if (n) Guard([&] { LogOddViewport(c, vp[0], nullptr); });
        }
        return;
    }
    if (!n) n = 1;
    p.vpScale = 1;
    for (UINT i = 0; i < n; ++i) {
        if (vp[i].TopLeftX != 0 || vp[i].TopLeftY != 0) continue;
        float k = 1;
        if (MapScaled(vp[i], p.w, p.h, p.sw, p.sh, &k)) {  // outer's size or its share: the slices' same share
            if (i == 0) p.vpScale = k;
            continue;
        }
        vp[i].Width = (float)p.sw;
        vp[i].Height = (float)p.sh;
    }
    Internal in;
    clones::RawScope raw;  // as it is: the clones' viewport fix would scale it to outer's clone again
    c->RSSetViewports(n, vp);
}

// B20 K5a diagnosis (run 2 of 2026-11-14: view 0 still squeezed by M_0's scale, no viewport fix logged): the first
// corner passes of the session log their first draws as the GPU gets them: views, VS and PS, the flags that gate the
// viewport mapping, the viewport, the scissor and the bound target.
int g_diagPasses[2] = {};  // per kind (0 G-buffer, 1 forward)
constexpr int kDiagPasses = 2, kDiagDraws = 48;
void DiagStart(Pass& p) {
    const int k = p.forward ? 1 : 0;
    // the first two, then both eyes' in every 1500th frame (six in all per kind: after the clones settled too)
    p.diag = p.corner && (g_diagPasses[k] < kDiagPasses || (g_frame % 1500 == 0 && g_diagPasses[k] < 3 * kDiagPasses));
    if (!p.diag) return;
    ++g_diagPasses[k];
    Log("MVR diag: %s pass of outer %s (corner): outer %u x %u, focus %u x %u, slices %u x %u, M0 a %.5f b %.5f, M1 a "
        "%.5f b %.5f, vs patched %d, vpOuter %d, view 1's slice %u",
        p.forward ? "forward" : "G-buffer", kEye[p.eye & 1], p.w, p.h, p.fw, p.fh, p.sw, p.sh,
        p.rows[mvrvs::kCbView0Row][0], p.rows[mvrvs::kCbView0Row + 1][1], p.rows[0][0], p.rows[1][1],
        (int)p.vsPatched, (int)p.vpOuter, (unsigned)p.viewSlice);
}
void DiagDraw(ID3D11DeviceContext* c, const char* what, int psKind) {
    Pass& p = g_p;
    if (!p.diag) return;
    ++p.diagSeen;
    D3D11_VIEWPORT both[2] = {};
    UINT n = p.inst ? 2 : 1;
    c->RSGetViewports(&n, both);
    const D3D11_VIEWPORT& vp = both[0];
    const float ew = (float)(p.inst ? p.w : p.sw), eh = (float)(p.inst ? p.h : p.sh);
    // the first 8 draws, then (run 4 of 2026-11-16: part of view 1 cut at outer's width) every draw whose viewport is
    // not the slices' (up to 40 per pass)
    const bool slices = n && vp.TopLeftX == 0 && vp.TopLeftY == 0 && vp.Width == ew && vp.Height == eh;
    if (p.diagDraws >= 8 && (slices || p.diagOdd >= 40)) return;
    if (p.diagDraws >= 8) ++p.diagOdd;
    ++p.diagDraws;
    ID3D11RasterizerState* rs = nullptr;
    c->RSGetState(&rs);
    D3D11_RASTERIZER_DESC rd{};
    if (rs) {
        rs->GetDesc(&rd);
        rs->Release();
    }
    D3D11_RECT sc{};
    UINT ns = 1;
    c->RSGetScissorRects(&ns, &sc);
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(1, &rtv, &dsv);
    char t[96] = "-";
    if (rtv || dsv) {
        ComPtr<ID3D11Resource> r;
        (rtv ? (ID3D11View*)rtv : (ID3D11View*)dsv)->GetResource(&r);
        const D3D11_TEXTURE2D_DESC d = DescOf(r.Get());
        int k = -1;
        FindView(rtv ? (ID3D11View*)rtv : (ID3D11View*)dsv, &k);
        snprintf(t, sizeof(t), "%s %ux%u arr %u x%u%s", rtv ? "rt" : "ds", d.Width, d.Height, d.ArraySize,
                 d.SampleDesc.Count, k >= 0 ? " (a copy's view)" : " (not a copy's view)");
    }
    if (rtv) rtv->Release();
    if (dsv) dsv->Release();
    Log("MVR diag:   %s draw %u (of the pass %u): views %u, vs patched %d, ps kind %d, vpOuter %d, paused %d, vpCheck %d, vp %.4f x %.4f "
        "at (%.1f, %.1f) (%u, view 1's %.1f x %.1f), scissor %s %ld,%ld..%ld,%ld, %s",
        what, p.diagDraws, p.diagSeen, (unsigned)p.views, (int)p.vsPatched, psKind, (int)p.vpOuter, (int)p.paused,
        (int)p.vpCheck, vp.Width, vp.Height, vp.TopLeftX, vp.TopLeftY, n, both[1].Width, both[1].Height, rd.ScissorEnable ? "on" : "off",
        sc.left, sc.top, sc.right, sc.bottom, t);
}

// A pass that runs plain: the G-buffer's focus group runs its own pass, the forward test has no comparison, the live
// forward's focus group runs its own forward pass.
// Why outer's CLiveTrackRender of eye `e` did not draw focus's map with MVR (the early run draws it then).
// O3: a reason why outer's CForwardRender of eye e left focus's transparent objects to the focus group.
void TransparentReason(int e, const char* why) {
    if (e < 0 || e > 1 || !why || !*why) return;
    char b[200];
    snprintf(b, sizeof(b), "%s %s", kEye[e], why);
    AddReason(g_ts.reasons, b);
    AddReason(g_ttot.reasons, b);
}

// O3: the eye's CPhase3Render color and depth are bound, and nothing else.
bool FwdPairBound(int e, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    if (e < 0 || e > 1 || !dsv || !rtv || !n || !rtv[0]) return false;
    for (UINT i = 1; i < n; ++i)
        if (rtv[i]) return false;
    ComPtr<ID3D11Resource> col, dep;
    rtv[0]->GetResource(&col);
    dsv->GetResource(&dep);
    return col.Get() == g_fwdPair[e][0] && dep.Get() == g_fwdPair[e][1];
}

bool HalfOf(const D3D11_TEXTURE2D_DESC& d, UINT w, UINT h) {
    const auto halfOf = [](UINT half, UINT whole) { return 2 * half + 1 >= whole && 2 * half <= whole + 1; };
    return w && h && halfOf(d.Width, w) && halfOf(d.Height, h);
}

// O3: a color at half the size of the eye's forward color, with a depth (CForwardRender's low-resolution transparent
// objects, from the draw queue). The game draws them after its TAA resolve: with DLSS SR the scene phase is over there
// and the target is half of outer's view size, or of the game's when it has no clone.
bool HalfTarget(int e, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    if (e < 0 || e > 1 || !dsv || !rtv || !n || !rtv[0] || !g_fwdPair[e][0]) return false;
    ComPtr<ID3D11Resource> r;
    rtv[0]->GetResource(&r);
    bool ok = false, okFull = false;
    const D3D11_TEXTURE2D_DESC d = DescOf(r.Get(), &ok), full = DescOf(g_fwdPair[e][0], &okFull);
    if (!ok || !okFull) return false;
    return HalfOf(d, full.Width, full.Height) ||
           (SrScene() && (HalfOf(d, g_sz.ow, g_sz.oh) || HalfOf(d, g_sz.gw, g_sz.gh)));
}

// O3: the eye's forward color, the engine's texture and its clones (compared only), noted at the start of a
// CForwardRender: the clones module binds targets with its lock held (SceneEnd, inside this task with DLSS SR), so a
// bind must not ask it which texture a clone stands for.
ID3D11Resource* g_fwdColors[6] = {};
void NoteForwardColors(int e) {
    for (ID3D11Resource*& r : g_fwdColors) r = nullptr;
    ID3D11Resource* color = g_fwdPair[e & 1][0];
    if (!color) return;
    ID3D11Resource* engine = EngineOf(color);
    g_fwdColors[0] = color;
    g_fwdColors[1] = engine;
    if (g_cloneFn) {
        g_fwdColors[2] = g_cloneFn(engine);
        return;
    }
    const clones::Set sets[] = {clones::Outer, clones::Focus, clones::OuterScene, clones::FocusScene};
    for (int i = 0; i < 4; ++i) g_fwdColors[2 + i] = clones::CloneOf(engine, sets[i]);
}
bool OnForwardColor(UINT n, ID3D11RenderTargetView* const* rtv) {
    if (!rtv || !n || !rtv[0]) return false;
    ComPtr<ID3D11Resource> r;
    rtv[0]->GetResource(&r);
    for (ID3D11Resource* x : g_fwdColors)
        if (x && x == r.Get()) return true;
    return false;
}

void FocusForwardBegin(uint8_t* task, int eye) {
    g_ff = FocusForward{};
    if (!g_fwdT || eye < 0 || eye > 1 || g_fwdTOk[eye] != g_frame) return;
    NoteForwardColors(eye);
    g_ff.task = task;
    g_ff.eye = eye;
}
void FocusForwardBind(UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    FocusForward& f = g_ff;
    f.onColor = OnForwardColor(n, rtv);
    f.onHalf = false;
    if (f.onColor && f.seg == 0) f.seg = 1;
    if (!f.onColor && f.seg == 1 && n && rtv && rtv[0]) f.seg = 2;
    if (f.onColor || !dsv || !n || !rtv || !rtv[0]) return;
    ComPtr<ID3D11Resource> r;
    rtv[0]->GetResource(&r);
    bool ok = false;
    const D3D11_TEXTURE2D_DESC d = DescOf(r.Get(), &ok);
    f.onHalf = ok && (HalfOf(d, g_sz.fw, g_sz.fh) || HalfOf(d, Cur().fw, Cur().fh));
}
void FocusForwardEnd() {
    for (FwdTStats* st : {&g_ts, &g_ttot}) {
        FwdTStats::Late& l = st->late[g_fwdTLow[g_ff.eye]];
        ++l.focus;
        l.first += g_ff.first;
        l.color += g_ff.late;
        l.half += g_ff.half;
    }
    g_testLive.focusFirst = g_ff.first;
    g_testLive.focusLate = g_ff.late;
    g_testLive.focusHalf = g_ff.half;
    g_ff = FocusForward{};
}

void BlurEnd() {
    const BlurPass b = g_blur;
    g_blur = BlurPass{};
    const int e = b.group & 1;
    if (b.group <= kOuterR) {
        g_blurOuter[e] = b.draws;
        g_blurFrame[e] = g_frame;
        return;
    }
    if (g_fwdTOk[e] != g_frame || g_blurFrame[e] != g_frame) return;
    const unsigned outer = g_blurOuter[e];
    for (FwdTStats* st : {&g_ts, &g_ttot}) {
        ++st->blurFrames[e];
        st->blurOuter[e] += outer;
        st->blurFocus[e] += b.draws;
    }
    g_blurFew[e] = b.draws * 4 < outer * 3 ? g_blurFew[e] + 1 : 0;
    if (g_blurFew[e] < kBlurFewFrames || g_blurWarned) return;
    g_blurWarned = true;
    Log("MVR forward transparent: WARNING: focus %s's CPostForwardBlurRender draws %u times, outer's %u (frame %llu, %u frames "
        "in a row): focus may miss the glow of lights and other sprites; mvr_forward_transparent=0 draws them as the game does",
        e ? "R" : "L", b.draws, outer, (unsigned long long)g_frame, g_blurFew[e]);
}

// O3 keep (FwdKeep): the slices of an array a view reaches (bit i: slice i).
unsigned ViewSlices(ID3D11View* v, bool depth) {
    UINT first = 0, size = 1;
    if (depth) {
        D3D11_DEPTH_STENCIL_VIEW_DESC d{};
        static_cast<ID3D11DepthStencilView*>(v)->GetDesc(&d);
        if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY) {
            first = d.Texture2DArray.FirstArraySlice;
            size = d.Texture2DArray.ArraySize;
        } else if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY) {
            first = d.Texture2DMSArray.FirstArraySlice;
            size = d.Texture2DMSArray.ArraySize;
        }
    } else {
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        static_cast<ID3D11RenderTargetView*>(v)->GetDesc(&d);
        if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY) {
            first = d.Texture2DArray.FirstArraySlice;
            size = d.Texture2DArray.ArraySize;
        } else if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY) {
            first = d.Texture2DMSArray.FirstArraySlice;
            size = d.Texture2DMSArray.ArraySize;
        }
    }
    unsigned m = 0;
    for (UINT s = 0; s < 4; ++s)
        if (s >= first && s - first < size) m |= 1u << s;
    return m;
}

// O3 keep: the bits of g_keep that a write into these slices of `r` reaches (slices: as ViewSlices).
unsigned KeepBits(ID3D11Resource* r, unsigned slices) {
    unsigned m = 0;
    for (int k = 0; k < 2 && r; ++k) {
        const KeepT& t = g_keep.t[k];
        if (!t.orig) continue;
        if (r == t.arr)  // a native copy's game texture too
            m |= (slices >> t.base & 3u) << (2 * k);
        else if (r == t.orig)
            m |= 1u << (2 * k);
        else if (r == t.clone)
            m |= 2u << (2 * k);
    }
    return m;
}
unsigned KeepViewBits(ID3D11View* v, bool depth) {
    if (!v) return 0;
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    if (!KeepBits(r.Get(), 15)) return 0;
    return KeepBits(r.Get(), ViewSlices(v, depth));
}
void KeepLose(unsigned bits, KeepLoss why) {
    bool any = false;
    for (int k = 0; k < 2; ++k) {
        KeepT& t = g_keep.t[k];
        if (((bits >> (2 * k)) & 1u) && t.keep0) {
            t.keep0 = false;
            any = true;
        }
        if (((bits >> (2 * k)) & 2u) && t.keep1) {
            t.keep1 = false;
            any = true;
        }
    }
    if (!any) return;
    for (KeepStats* st : {&g_ks, &g_kstot}) ++st->lost[why];
    if (!g_keep.t[0].keep0 && !g_keep.t[0].keep1 && !g_keep.t[1].keep0 && !g_keep.t[1].keep1) g_keep = FwdKeep{};
}

// The bound depth-stencil state writes depth or stencil (null: the default state, which writes depth).
bool DsWrites(ID3D11DeviceContext* c) {
    ComPtr<ID3D11DepthStencilState> st;
    UINT ref = 0;
    c->OMGetDepthStencilState(&st, &ref);
    if (!st) return true;
    D3D11_DEPTH_STENCIL_DESC d{};
    st->GetDesc(&d);
    if (d.DepthEnable && d.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO) return true;
    if (!d.StencilEnable || !d.StencilWriteMask) return false;
    const auto keeps = [](const D3D11_DEPTH_STENCILOP_DESC& o) {
        return o.StencilFailOp == D3D11_STENCIL_OP_KEEP && o.StencilDepthFailOp == D3D11_STENCIL_OP_KEEP &&
               o.StencilPassOp == D3D11_STENCIL_OP_KEEP;
    };
    return !keeps(d.FrontFace) || !keeps(d.BackFace);
}
bool DsvReadOnly(ID3D11DepthStencilView* v) {
    D3D11_DEPTH_STENCIL_VIEW_DESC d{};
    v->GetDesc(&d);
    const bool stencil = d.Format == DXGI_FORMAT_D24_UNORM_S8_UINT || d.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    return (d.Flags & D3D11_DSV_READ_ONLY_DEPTH) && (!stencil || (d.Flags & D3D11_DSV_READ_ONLY_STENCIL));
}

// O3 keep: the targets bound now, whose next draws write the kept slices they reach.
void KeepBind(UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    unsigned cm = 0;
    for (UINT i = 0; i < n && rtv; ++i) cm |= KeepViewBits(rtv[i], false);
    g_keep.colorMask = cm;
    g_keep.depthMask = dsv && !DsvReadOnly(dsv) ? KeepViewBits(dsv, true) : 0;
}
void KeepDraw(ID3D11DeviceContext* c) {
    if (g_keep.colorMask) KeepLose(g_keep.colorMask, KeepLostDraw);
    if (g_keep.armed && g_keep.depthMask && DsWrites(c)) {
        for (KeepStats* st : {&g_ks, &g_kstot}) ++st->dsWrites;
        KeepLose(g_keep.depthMask, KeepLostDraw);
    }
}

void LtReason(int e, const char* why) {
    if (e < 0 || e > 1 || !why || !*why) return;
    char b[200];
    snprintf(b, sizeof(b), "%s %s", kEye[e], why);
    AddReason(g_lts.mvrReasons, b);
    AddReason(g_ltot.mvrReasons, b);
}

void PassRefused(bool forward, bool live, int e, const char* why, bool lt = false) {
    if (live) g_fwdDone[e & 1] = g_frame;
    if (lt)
        LtReason(e, why);
    else if (live)
        FwdReason(e, why);
    else if (forward)
        FwdRefused(why);
    else
        Own(e, why);
}

// Outer's G-buffer pass (or, forward = true, outer's forward pass: outer L's of the forward test, B9c, or either eye's
// live one, B9d; with lt = true outer's CLiveTrackRender) begins.
void PassBegin(uint8_t* task, int e, bool forward, bool live = false, bool lt = false) {
    Pass& p = g_p;
    ResetLastTex();
    if (!forward) g_stash[e].valid = false;
    if (p.part != PartNone) {  // a pass whose task did not end (should not happen)
        ReleasePassRefs(p);
        p = Pass{};
    }
    if (!g_enabled) return;
    const Win& win = g_win[e];
    if (!win.valid || win.frame != g_frame) return PassRefused(forward, live, e, "no focus window in outer's pass", lt);
    ID3D11DeviceContext* c = Imm();
    if (!c || !EnsureGpu(c)) return PassRefused(forward, live, e, "no D3D11 objects", lt);
    if (g_g.api == mvrvs::Api::None)
        return PassRefused(forward, live, e, "the graphics card cannot draw a second view", lt);
    ID3D11RenderTargetView* rt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* ds = nullptr;
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, &ds);
    auto release = [&] {
        for (ID3D11RenderTargetView* v : rt)
            if (v) v->Release();
        if (ds) ds->Release();
    };
    const ComPtr<ID3D11Resource> main = MainOf(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, ds);
    if (!main) {  // the game binds the G-buffer inside the task
        release();
        p = Pass{};
        p.part = PartWait;
        p.eye = e;
        p.task = task;
        p.t0 = NowMs();
        p.forward = forward;
        p.live = live;
        p.lt = lt;
        return;
    }
    if (const char* why = StartMvr(c, main.Get(), e, task, NowMs(), forward, live, lt)) {
        if (forward && !lt && OuterCloned() && Cfg().mvrCorner)
            WantCornerMs(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, ds);
        release();
        return PassRefused(forward, live, e, why, lt);
    }
    // The targets the previous tasks left: bound again through the detour, so the pass starts on copies.
    c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, ds);
    release();
}

// A bind or clear while outer's pass waits for its first targets: the MVR part starts on them (true) or the pass runs
// plain (false, the reason counted).
bool StartAtFirst(ID3D11DeviceContext* c, ID3D11Resource* main, UINT n = 0, ID3D11RenderTargetView* const* rtv = nullptr,
                  ID3D11DepthStencilView* dsv = nullptr) {
    Pass& p = g_p;
    const int e = p.eye;
    const Win& win = g_win[e];
    bool ok = false;
    const D3D11_TEXTURE2D_DESC md = SeenDescOf(main, &ok);  // B20 K5: an outer slice array's corner
    // B20 K2: outer's clones are at outer's size (S2.2: its render size with DLSS SR)
    const Sizes cur = Cur();
    const bool outerSize = ok && OuterCloned() && md.Width == cur.ow && md.Height == cur.oh;
    if (ok && win.w && !outerSize && (md.Width != win.w || md.Height != win.h)) {  // not the G-buffer yet: wait on
        ++p.waitBinds;
        return false;
    }
    const unsigned waited = p.waitBinds;
    const bool forward = p.forward, live = p.live, lt = p.lt, fwdT = p.fwdT;
    const unsigned halfDraws = p.halfDraws;
    // O3 keep: what CPhase3Render's pass of this eye left in the copies, untouched since (FwdKeep)
    FwdKeep keep;
    if (fwdT && g_fwdT == 2 && g_keep.armed && g_keep.eye == e && g_keep.frame == g_frame) keep = g_keep;
    if (keep.armed) g_keep = FwdKeep{};
    if (const char* why = StartMvr(c, main, e, p.task, p.t0, forward, live, lt)) {
        if (forward && !lt && !fwdT && OuterCloned() && Cfg().mvrCorner) WantCornerMs(n, rtv, dsv);  // B20 K5: the colors too
        p = Pass{};
        if (fwdT)
            TransparentReason(e, why);
        else
            PassRefused(forward, live, e, why, lt);
        return false;
    }
    g_p.lateStarts = 1;
    g_p.waitBinds = waited;
    g_p.fwdT = fwdT;
    g_p.halfDraws = halfDraws;
    if (fwdT && (FourDrewForward() || keep.family)) {  // the copies of outer L's forward pass hold this eye's images
        g_p.family = true;
        g_p.base = e ? kRightBase : 0;
    }
    if (keep.armed) {
        for (KeepStats* st : {&g_ks, &g_kstot}) ++st->used;
        for (int k = 0; k < 2; ++k) {
            g_p.keepOrig[k] = keep.t[k].orig;
            g_p.keep0[k] = keep.t[k].keep0;
            g_p.keep1[k] = keep.t[k].keep1;
        }
    }
    return true;
}

void ShotOuter(ID3D11DeviceContext* c);
void ForwardEnd(ID3D11DeviceContext* c);
void ShotFocusBefore(ID3D11DeviceContext* c);
void ShotFocusAfter(ID3D11DeviceContext* c);
void ReportShot();

// The stash's texture for a mask `res` (described by d, drawn in format fmt), made when it does not fit.
bool MaskStash(StashM& m, ID3D11Resource* res, const D3D11_TEXTURE2D_DESC& d, DXGI_FORMAT fmt) {
    if (!m.tex || !SameLayout(m.desc, d) || m.fmt != fmt) {
        m = StashM{};
        D3D11_TEXTURE2D_DESC sd = d;
        sd.MiscFlags = 0;
        sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = fmt;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D = {0, 1};
        if (FAILED(g_g.dev->CreateTexture2D(&sd, nullptr, &m.tex)) ||
            FAILED(g_g.dev->CreateShaderResourceView(m.tex.Get(), &sv, &m.srv))) {
            m = StashM{};
            return false;
        }
        m.desc = d;
        m.fmt = fmt;
    }
    m.orig = res;
    return true;
}

void PassEnd(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    if (p.forward) return ForwardEnd(c);
    if (p.part == PartWait) {  // the task bound nothing
        const int e = p.eye;
        p = Pass{};
        return Own(e, "outer's pass bound no target at the game's size");
    }
    if (p.part == PartMvr) EndMvr(c, true);
    if (p.fourTail) FourTailClose(c);
    if (const LtJitter& lj = g_ltJit[p.eye & 1]; lj.frame == g_frame) {  // view 1 of both passes at one jitter?
        const float d = std::max(std::fabs(lj.jit[0] - p.jit[0]), std::fabs(lj.jit[1] - p.jit[1]));
        const bool same = lj.known == p.jitterKnown && d == 0;
        for (LtStats* st : {&g_lts, &g_ltot}) {
            ++(same ? st->jitSame : st->jitDiff)[p.eye & 1];
            st->jitMax = std::max(st->jitMax, d);
        }
    }
    Stash& s = g_stash[p.eye];
    s.nm = 0;
    const gpu::Span maskSpan = p.eye ? gpu::MaskStashR : gpu::MaskStashL;
    gpu::SpanBegin(maskSpan);
    // The game binds the G-buffer again after the masks without drawing (run 3): only draws there miss focus.
    if (p.lateDraws) {
        PassFailed(p, "draws into an outer-size target after the masks");
        if (g_tailLogs < 4) {
            ++g_tailLogs;
            Log("MVR G-buffer: outer %s's tail in frame %llu (late binds %u, late draws %u): %s (%u draws)", kEye[p.eye],
                (unsigned long long)g_frame, p.lateBinds, p.lateDraws, p.tailSeq.c_str(), p.tailDraws);
        }
    }
    for (size_t i = 0; i < p.masks.size() && !p.failed; ++i) {
        StashM& m = s.m[s.nm];
        ID3D11Resource* res = p.masks[i].first;
        bool ok = false;
        const D3D11_TEXTURE2D_DESC d = DescOf(res, &ok);
        if (!ok || d.ArraySize != 1 || d.SampleDesc.Count != 1) continue;
        if (!MaskStash(m, res, d, p.masks[i].second)) {
            PassFailed(p, "mask stash");
            break;
        }
        {
            Internal in;
            c->CopyResource(m.tex.Get(), res);
        }
        ++s.nm;
    }
    gpu::SpanEnd(maskSpan);
    s.valid = !p.failed && s.n > 0;
    s.corner = p.corner;
    s.frame = g_frame;
    if (p.fourMain && p.failed) FourStop(p.why.c_str());
    if (p.fourTail) FourFinish(c);
    if (p.corner) {
        ++g_st.corner[p.eye];
        ++g_tot.corner[p.eye];
    }
    if (p.sr) {
        ++g_st.sr[p.eye];
        ++g_tot.sr[p.eye];
    }
    g_st.oddViewports += p.oddViewports;
    g_tot.oddViewports += p.oddViewports;
    g_st.vpFixes[0] += p.vpFixes;
    g_tot.vpFixes[0] += p.vpFixes;
    const Win& win = g_win[p.eye];
    s.sx = win.sx;
    s.ox = win.ox;
    s.sy = win.sy;
    s.oy = win.oy;
    const int e = p.eye;
    ++g_st.passes[e];
    ++g_tot.passes[e];
    const double ms = NowMs() - p.t0;
    g_st.passMs[e] += ms;
    g_tot.passMs[e] += ms;
    if (e == 0) FourPassMs(ms, p.fourMain);
    if (p.failed) {
        ++g_st.passFailed[e];
        ++g_tot.passFailed[e];
        if (p.why != g_lastFail) {
            g_lastFail = p.why;
            Log("MVR G-buffer: outer %s's pass gave no stash in frame %llu: %s (logged once per reason)", kEye[e],
                (unsigned long long)g_frame, p.why.c_str());
        }
    }
    (p.jitterKnown ? g_st.jitterKnown : g_st.jitterUnknown) += 1;
    (p.jitterKnown ? g_tot.jitterKnown : g_tot.jitterUnknown) += 1;
    for (Stats* st : {&g_st, &g_tot}) {
        st->plainSets += p.plainSets;
        st->cbRebinds += p.cbRebinds;
        st->cbGame += p.cbGame;
        st->mixed += p.mixed;
        st->lateBinds += p.lateBinds;
        st->lateDraws += p.lateDraws;
        st->mapFailures += p.mapFailures;
        st->viewsFailures += p.viewsFailures;
        st->lateStarts += p.lateStarts;
        st->waitBinds += p.waitBinds;
        st->gbufPsDraws += p.gbufPsDraws;
        st->gbufPsKept += p.gbufPsKept;
    }
    TestState& t = g_test;
    ++t.passes;
    t.gbufPsDraws = p.gbufPsDraws;
    t.gbufPsKept = p.gbufPsKept;
    t.liveTrack = p.liveTrackOk;
    t.srvMisses = p.srvMisses;
    t.binds = p.binds;
    t.clears = p.clears;
    t.mapFailures = p.mapFailures;
    t.patchedSets = p.patchedSets;
    t.plainSets = p.plainSets;
    t.cbRebinds = p.cbRebinds;
    t.copiedBack = p.copiedBack;
    t.native = p.nativeUsed;
    t.stashed = (unsigned)s.n;
    t.masks = (unsigned)s.nm;
    t.viewsFailures = p.viewsFailures;
    t.stashValid = s.valid;
    t.jitterKnown = p.jitterKnown;
    t.lateStart = p.lateStarts != 0;
    t.corner = p.corner;
    t.sr = p.sr;
    t.oddViewports = p.oddViewports;
    t.inst = p.inst;
    t.viewDraws = p.viewDraws;
    t.twinDraws = p.twinDraws;
    t.sw = p.sw;
    t.sh = p.sh;
    memcpy(t.rows[0], p.rows[0], sizeof(t.rows[0]));
    memcpy(t.rows[1], p.rows[1], sizeof(t.rows[1]));
    if (g_shot.armed && e == 0 && !g_shot.outerDone) {
        g_shot.pass = p;
        g_shot.pass.slot3 = nullptr;
        g_shot.pass.psSlot3 = nullptr;
        g_shot.pass.masks.clear();
        ShotOuter(c);
    }
    ReleasePassRefs(p);
    p = Pass{};
}

// Mode 3: the conservative copy of the eye's forward depth for the focus group's velocity pass (VelocityDsv). On failure
// the velocity pass tests against the exact depth (no copy this frame).
void VelocityDepth(ID3D11DeviceContext* c, Copy* cp, ID3D11Texture2D* clone) {
    VelDepth* slot = VelSlot(g_vel[g_p.eye], cp->orig);
    if (!slot) return;
    VelDepth& v = *slot;
    v.frame = 0;
    D3D11_TEXTURE2D_DESC d{}, have{};
    clone->GetDesc(&d);
    d.MiscFlags &= ~(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
                     D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_GDI_COMPATIBLE);
    if (v.tex) v.tex->GetDesc(&have);
    if (!v.tex || !SameLayout(have, d)) {
        v.tex.Reset();
        if (FAILED(g_g.dev->CreateTexture2D(&d, nullptr, &v.tex))) return;
    }
    DXGI_FORMAT dsvF, srvF;
    DepthFormats(d.Format, dsvF, srvF);
    D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = dsvF;
    dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    auto* dsv = dsvF == DXGI_FORMAT_UNKNOWN ? nullptr
                                            : (ID3D11DepthStencilView*)CloneViewOf(v.tex.Get(), 1, &dv, sizeof(dv));
    if (!dsv) return;
    DepthPass(c, cp->depthSrv.Get(), dsv, g_p.fw, g_p.fh, DepthBias(), DepthSlope(), DepthDilate(), nullptr, SliceFor(*cp), DepthMetres());
    v.orig = cp->orig;
    v.frame = g_frame;
}

bool IsRg16(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R16G16_TYPELESS || f == DXGI_FORMAT_R16G16_FLOAT || f == DXGI_FORMAT_R16G16_UNORM ||
           f == DXGI_FORMAT_R16G16_SNORM || f == DXGI_FORMAT_R16G16_UINT || f == DXGI_FORMAT_R16G16_SINT;
}

// Mode 3, a bind in a focus group: the velocity pass (an R16G16 target of the depth's size with focus's depth clone)
// gets the conservative copy of this frame in place of the depth clone, with the game view's description. Null: as is.
ID3D11DepthStencilView* VelocityDsv(ID3D11RenderTargetView* rt, ID3D11DepthStencilView* ds) {
    if (g_curFocus < 0 || g_curFocus > 1 || (!FocusSwapped() && !FocusAtGame())) return nullptr;
    ComPtr<ID3D11Resource> dr, rr;
    ds->GetResource(&dr);
    if (!dr) return nullptr;
    // B20 K4: focus's depth target (at the game's size the engine's texture or its twin)
    const VelDepth* found = nullptr;
    for (const VelDepth& c : g_vel[g_curFocus])
        if (c.frame == g_frame && c.tex && dr.Get() == (ID3D11Resource*)FocusTarget(c.orig)) {
            found = &c;
            break;
        }
    if (!found) return nullptr;
    const VelDepth& v = *found;
    rt->GetResource(&rr);
    bool ok = false;
    const D3D11_TEXTURE2D_DESC rd = DescOf(rr.Get(), &ok);
    D3D11_TEXTURE2D_DESC vd{};
    v.tex->GetDesc(&vd);
    if (!ok || !IsRg16(rd.Format) || rd.Width != vd.Width || rd.Height != vd.Height) return nullptr;
    D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
    ds->GetDesc(&dd);
    return (ID3D11DepthStencilView*)CloneViewOf(v.tex.Get(), 1, &dd, sizeof(dd));
}

// Mode 3 in the corner layout, a bind outside the focus groups: outer's velocity pass (an R16G16 target of the copy's
// size with outer's forward depth from this frame's pass) gets the conservative copy g_velOut. Null: as is.
ID3D11DepthStencilView* OuterVelocityDsv(ID3D11RenderTargetView* rt, ID3D11DepthStencilView* ds) {
    ComPtr<ID3D11Resource> dr, rr;
    ds->GetResource(&dr);
    if (!dr) return nullptr;
    const VelDepth* found = nullptr;
    D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
    ds->GetDesc(&dd);
    const bool right = g_four_rightIn;  // outer R's group on its own copies
    for (const VelDepth& c : right ? g_velRight : g_velOut)
        if (c.tex && c.orig == dr.Get() && c.frame == g_frame) {
            found = &c;
            break;
        }
    if (!found) return nullptr;
    const VelDepth& v = *found;
    rt->GetResource(&rr);
    bool ok = false;
    const D3D11_TEXTURE2D_DESC rd = DescOf(rr.Get(), &ok);
    D3D11_TEXTURE2D_DESC vd{};
    v.tex->GetDesc(&vd);
    if (!ok || !IsRg16(rd.Format) || rd.Width != vd.Width || rd.Height != vd.Height) return nullptr;
    if (right && dd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY && dd.Texture2DArray.ArraySize == 1) {  // its slice
        const UINT mip = dd.Texture2DArray.MipSlice;
        dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        dd.Texture2DArray = {};
        dd.Texture2D.MipSlice = mip;
    }
    if (dd.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D) return nullptr;
    auto* out = (ID3D11DepthStencilView*)CloneViewOf(v.tex.Get(), 1, &dd, sizeof(dd));
    if (out && !g_velOutLogged) {
        g_velOutLogged = true;
        Log("MVR forward: outer's velocity pass (%ux%u) draws on a conservative copy of outer's forward depth (mode 3 in "
            "the corner layout)",
            rd.Width, rd.Height);
    }
    return out;
}

// B9d: the corners of slice 1 of the live forward pass into focus's clones (colors by copy, the depth by
// mvr_forward_depth: as drawn by default; a farther depth thins out the crowd in the stands, run 3), then its clears of
// other-size targets on their clones. Everything is checked before the first
// write, so a refused pass leaves the clones as the early run left them.
void ForwardToClones(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    struct Target {
        Copy* cp;
        ID3D11Texture2D* clone;
        ID3D11DepthStencilView* dsv;
        ID3D11RenderTargetView* rtv;  // B12: a multisampled color (the clone's view; the corner by PSColorOutMs)
        bool ms;
        UINT w, h;    // the corner: focus's size, or the clone's for a target of another size
        bool other;   // Copy::other
    };
    t_step = "the check of focus's clones of the outer-size targets";
    std::vector<Target> ts;
    std::vector<Copy*> sliced;  // B12 step 5: focus's clone is the slice view 1 drew into (nothing to copy)
    for (Copy& cp : g_copies) {
        if (!cp.used || !cp.filled || cp.tw != p.w || cp.th != p.h) continue;
        if (const int fs = FocusSliceOfCopy(cp)) {
            if (fs != (int)(cp.base + SliceFor(cp)))
                return PassFailed(p, "focus's clone of a forward target is another slice than view 1 drew into");
            sliced.push_back(&cp);
            continue;
        }
        if (SliceFor(cp) != 1 && !cp.family) return PassFailed(p, "view 1 in slice 2 of a forward target without a slice clone");
        // B20 K4: focus's target (in the corner layout cp.orig is outer's clone; at the game's size the engine's texture)
        ID3D11Texture2D* clone = FocusTarget(cp.orig);
        if (!clone) return PassFailed(p, "a forward target without a focus clone");
        D3D11_TEXTURE2D_DESC cd{};
        clone->GetDesc(&cd);
        if (cd.Width != p.fw || cd.Height != p.fh || cd.Format != cp.desc.Format ||
            cd.SampleDesc.Count != cp.desc.SampleDesc.Count || cd.SampleDesc.Quality != cp.desc.SampleDesc.Quality ||
            cd.ArraySize != 1)
            return PassFailed(p, "a forward target's focus clone of another size or format");
        const bool ms = cd.SampleDesc.Count > 1;
        ID3D11DepthStencilView* dsv = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        if (cp.depth) {
            if (!cp.depthSrv) return PassFailed(p, "the forward depth format has no shader view");
            DXGI_FORMAT dsvF, srvF;
            DepthFormats(cd.Format, dsvF, srvF);
            D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
            dv.Format = dsvF;
            dv.ViewDimension = ms ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
            dsv = dsvF == DXGI_FORMAT_UNKNOWN ? nullptr
                                              : (ID3D11DepthStencilView*)CloneViewOf(clone, 1, &dv, sizeof(dv));
            if (!dsv) return PassFailed(p, "no depth view on focus's depth clone");
        } else if (ms) {
            if (cp.viewFmt == DXGI_FORMAT_UNKNOWN || !(cp.desc.BindFlags & D3D11_BIND_SHADER_RESOURCE))
                return PassFailed(p, "a multisampled forward color without a shader view");
            if (!cp.colorSrv) {
                D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
                sv.Format = cp.viewFmt;
                sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
                sv.Texture2DMSArray = {0, 2};
                if (FAILED(g_g.dev->CreateShaderResourceView(cp.arr.Get(), &sv, &cp.colorSrv)))
                    return PassFailed(p, "no shader view on a multisampled forward color");
            }
            D3D11_RENDER_TARGET_VIEW_DESC rv{};
            rv.Format = cp.viewFmt;
            rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
            rtv = (ID3D11RenderTargetView*)CloneViewOf(clone, 0, &rv, sizeof(rv));
            if (!rtv) return PassFailed(p, "no target view on a multisampled color clone");
        }
        ts.push_back({&cp, clone, dsv, rtv, ms, p.fw, p.fh, false});
    }
    if (ts.empty() && sliced.empty()) return PassFailed(p, "no outer-size forward target");
    // Targets of another size view 1 drew into (their clones and sizes checked at the bind).
    t_step = "the check of focus's clones of the targets of another size";
    std::vector<ID3D11Resource*> otherOrigs;
    for (Copy& cp : g_copies) {
        if (!cp.used || !cp.filled || !cp.other) continue;
        ID3D11Texture2D* clone = FocusTarget(cp.orig);
        if (!clone) return PassFailed(p, "a target of another size without a focus clone");
        D3D11_TEXTURE2D_DESC cd{};
        clone->GetDesc(&cd);
        if (cd.Format != cp.desc.Format || cd.SampleDesc.Count != 1 || cd.ArraySize != 1 || cd.Width > cp.aw ||
            cd.Height > cp.ah)
            return PassFailed(p, "a target of another size whose focus clone changed");
        ID3D11DepthStencilView* dsv = nullptr;
        if (cp.depth) {
            if (!cp.depthSrv) return PassFailed(p, "a depth of another size without a shader view");
            DXGI_FORMAT dsvF, srvF;
            DepthFormats(cd.Format, dsvF, srvF);
            D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
            dv.Format = dsvF;
            dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
            dsv = dsvF == DXGI_FORMAT_UNKNOWN ? nullptr
                                              : (ID3D11DepthStencilView*)CloneViewOf(clone, 1, &dv, sizeof(dv));
            if (!dsv) return PassFailed(p, "no depth view on focus's depth clone of another size");
        }
        ts.push_back({&cp, clone, dsv, nullptr, false, cd.Width, cd.Height, true});
        otherOrigs.push_back(cp.orig);
    }
    struct Clear {
        const OtherClear* oc;
        ID3D11View* v;
    };
    t_step = "the views for the clears of targets of another size";
    std::vector<Clear> cs;
    unsigned misses = 0;
    for (const OtherClear& oc : g_otherClears) {
        // A target view 1 drew into: slice 1 got the clear before its draws and goes into the clone below.
        if (std::find(otherOrigs.begin(), otherOrigs.end(), oc.res) != otherOrigs.end()) continue;
        ID3D11Texture2D* clone = FocusTarget(oc.orig);  // B20 K4: at the game's size the engine's texture or its twin
        // A texture focus shares with outer: the game's clear went to it already (with outer cloned the engine's
        // texture is focus's own; a repeated clear of a shared one clears it the same way).
        if (!clone || (!OuterCloned() && (ID3D11Resource*)clone == oc.orig)) {
            ++misses;
            continue;
        }
        ID3D11View* v = oc.depth ? CloneViewOf(clone, 1, &oc.dd, sizeof(oc.dd)) : CloneViewOf(clone, 0, &oc.rd, sizeof(oc.rd));
        if (!v) return PassFailed(p, "no view on the focus clone of a cleared target of another size");
        cs.push_back({&oc, v});
    }
    t_step = "the writes into focus's clones";
    clones::RawScope raw;  // outer's group: the bind fix would put the originals in place of focus's clones
    const gpu::Span span = p.fwdT ? (p.eye ? gpu::O3OutR : gpu::O3OutL) : (p.eye ? gpu::FwdOutR : gpu::FwdOutL);
    gpu::SpanBegin(span);
    for (const Target& t : ts) {
        if (t.dsv && t.other) {  // as drawn (the velocity pass reads the pass's own depth)
            DepthPass(c, t.cp->depthSrv.Get(), t.dsv, t.w, t.h, 0u, 0.0f, false, nullptr, t.cp->base + SliceFor(*t.cp));
        } else if (t.dsv && p.fwdT && g_fwdT == 2 && !p.depthWritten) {
            ++p.outSkips;  // O3: view 1 wrote no depth or stencil, focus's clone holds it
        } else if (t.dsv) {
            // O3: slice 1 came in from focus's clone as CPhase3Render's pass left it (with its bias): back as it is
            const bool stash = !p.fwdT && g_fwdDepth == 2, bias = !p.fwdT && (g_fwdDepth == 1 || stash);
            DepthPass(c, t.cp->depthSrv.Get(), t.dsv, p.fw, p.fh, bias ? DepthBias() : 0u,
                      stash ? DepthSlope() : 0.0f, stash && DepthDilate(), t.ms ? g_g.psDepthMs.Get() : nullptr, t.cp->base + SliceFor(*t.cp));
            // Mode 3's copy for the velocity pass: a single-sample R16G16 target cannot take a multisampled depth.
            if (g_fwdDepth == 3 && !t.ms && !p.fwdT) VelocityDepth(c, t.cp, t.clone);
        } else if (t.ms) {
            ColorPassMs(c, t.cp->colorSrv.Get(), t.rtv, p.fw, p.fh, g_g.psColorOutMs.Get());
        } else {
            const D3D11_BOX box{0, 0, 0, t.w, t.h, 1};
            Internal in;
            c->CopySubresourceRegion(t.clone, 0, 0, 0, 0, t.cp->arr.Get(),
                                     D3D11CalcSubresource(0, t.cp->base + SliceFor(*t.cp), t.cp->desc.MipLevels), &box);
        }
        NoteOrig(t.cp->orig);
    }
    for (Copy* cp : sliced) NoteOrig(cp->orig);  // focus R's slice of it (the twin) is wanted the same way
    gpu::SpanEnd(span);
    t_step = "the clears of focus's clones of another size";
    {
        Internal in;
        for (const Clear& k : cs) {
            if (k.oc->depth)
                c->ClearDepthStencilView((ID3D11DepthStencilView*)k.v, k.oc->flags, k.oc->d, k.oc->s);
            else
                c->ClearRenderTargetView((ID3D11RenderTargetView*)k.v, k.oc->col);
            NoteOrig(k.oc->orig);
        }
    }
    for (FwdStats* st : {&g_fs, &g_ftot}) {
        st->otherClears += cs.size();
        st->otherClearMisses += misses;
    }
    g_testLive.otherClears += (unsigned)cs.size();
    g_testLive.otherClearMisses += misses;
    p.otherTargets = (unsigned)otherOrigs.size();
}

// O3: the eye's forward color and depth of the live pass that just put view 1 into focus's clones (outer's
// CForwardRender starts its MVR part on them). Unknown when there were others at the game's size.
void NoteForwardPair(int e) {
    ID3D11Resource* col = nullptr;
    ID3D11Resource* dep = nullptr;
    bool more = false;
    for (const Copy& cp : g_copies) {
        if (!cp.used || !cp.filled || cp.other || cp.tw != g_p.w || cp.th != g_p.h) continue;
        ID3D11Resource*& slot = cp.depth ? dep : col;
        more |= slot != nullptr;
        slot = cp.orig;
    }
    g_fwdPair[e & 1][0] = more ? nullptr : col;
    g_fwdPair[e & 1][1] = more ? nullptr : dep;
    g_fwdPairFrame[e & 1] = g_frame;
    // O3 keep: the pair's copies now hold the game's textures in slice 0 and focus's clones in slice 1 (no depth bias
    // on the way out, single-sample, one mip, focus's clone not a slice of the copy).
    g_keep = FwdKeep{};
    if (g_fwdT != 2 || more || !col || !dep || g_fwdDepth == 1 || g_fwdDepth == 2) return;
    FwdKeep k;
    for (Copy& cp : g_copies) {
        if (!cp.used || !cp.filled || cp.other || cp.tw != g_p.w || cp.th != g_p.h) continue;
        if (cp.orig != (cp.depth ? dep : col)) continue;
        // In the corner layout the corners: slice 0's holds outer's clone, slice 1's focus's target.
        if (cp.desc.SampleDesc.Count != 1 || cp.desc.MipLevels != 1 || FocusSliceOfCopy(cp) || SliceFor(cp) != 1)
            continue;
        ID3D11Texture2D* clone = FocusTarget(cp.orig);
        if (!clone) continue;
        KeepT& t = k.t[cp.depth ? 1 : 0];
        t.orig = cp.orig;
        t.arr = cp.arr.Get();
        t.clone = clone;
        t.native = cp.native;
        t.keep0 = !cp.native;  // a native copy's slice 0 is the game's texture (never copied)
        t.keep1 = true;
    }
    if (!k.t[0].orig && !k.t[1].orig) return;
    k.armed = true;
    k.family = g_p.family;
    k.eye = e & 1;
    k.frame = g_frame;
    g_keep = k;
    for (KeepStats* st : {&g_ks, &g_kstot}) ++st->armed;
    ID3D11DeviceContext* c = Imm();
    ID3D11RenderTargetView* rt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* ds = nullptr;
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, &ds);
    KeepBind(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, ds);
    for (ID3D11RenderTargetView* v : rt)
        if (v) v->Release();
    if (ds) ds->Release();
}

void TransparentEnd(ID3D11DeviceContext* c);  // below

// End of a live forward pass (B9d): view 1 into focus's clones, or the focus group runs its own pass.
void LiveEnd(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    const int e = p.eye;
    g_fwdDone[e & 1] = g_frame;
    if (p.part == PartWait) {
        p = Pass{};
        return FwdReason(e, "outer's forward pass bound no target at the game's size");
    }
    if (p.part == PartMvr) EndMvr(c, true);
    t_step = "the slice shot";
    if (g_sliceShot.armed && g_sliceShot.frame == g_frame && e == 0) {  // B20 K5a diagnosis
        g_sliceShot.armed = false;
        for (Copy& cp : g_copies) {
            if (!cp.used || !cp.native || cp.slices < 3 || cp.depth || cp.desc.SampleDesc.Count < 2) continue;
            const DXGI_FORMAT f = cp.viewFmt != DXGI_FORMAT_UNKNOWN ? cp.viewFmt : cp.desc.Format;
            D3D11_TEXTURE2D_DESC d = cp.desc;
            d.ArraySize = 1;
            d.MipLevels = 1;
            d.Format = f;
            d.SampleDesc = {1, 0};
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            d.MiscFlags = 0;
            d.CPUAccessFlags = 0;
            d.Usage = D3D11_USAGE_DEFAULT;
            Internal in;
            clones::RawScope raw;
            for (int k = 0; k < kSliceShots; ++k) {
                ComPtr<ID3D11Texture2D>& t = g_sliceShot.tex[k];
                if (!t || !SameLayout(DescOf(t.Get()), d)) {
                    t.Reset();
                    if (FAILED(g_g.dev->CreateTexture2D(&d, nullptr, &t))) break;
                }
                c->ResolveSubresource(t.Get(), 0, cp.arr.Get(), D3D11CalcSubresource(0, k, 1), f);
                shots::Grab(c, t.Get(), g_sliceShot.base + k);
            }
            Log("MVR diag: shot of outer L's forward color slices: %u x %u fmt %d x%u (outer %u x %u in slice 0's corner)",
                cp.desc.Width, cp.desc.Height, (int)f, cp.desc.SampleDesc.Count, p.w, p.h);
            break;
        }
    }
    g_st.vpFixes[1] += p.vpFixes;  // B20 K5a
    g_tot.vpFixes[1] += p.vpFixes;
    t_step = "the checks of the pass";
    if (p.lateDraws) PassFailed(p, "draws into an outer-size target after the MVR part");
    if (p.pausedDraws) {
        const std::string why = "draws into targets of other sizes (focus would miss them)" +
                                (p.otherWhy.empty() ? std::string() : ": " + p.otherWhy);
        PassFailed(p, why.c_str());
    }
    if (p.plainDraws > p.pausedDraws) PassFailed(p, "draws with one view (VS or PS without the patch)");
    if (!p.failed) ForwardToClones(c);
    if (p.fourMain && !p.failed) FourForwardOut(c);
    t_step = "the counters of the pass";
    const double ms = NowMs() - p.t0;
    for (FwdStats* st : {&g_fs, &g_ftot}) {
        ++st->passes[e];
        st->ms[e] += ms;
        st->draws += p.draws;
        if (p.otherMaps) ++st->otherPasses[e];
        st->otherDraws += p.otherDraws;
        if (!p.failed) st->otherTargets += p.otherTargets;
        st->copyIns += p.copyIns;
        st->clearFills += p.clearFills;
        st->msTargets += p.msTargets;
        st->colorSkips += p.colorSkips;
        st->sliceTargets[e] += p.sliceTargets;
        st->sliceClears += p.sliceClears;
        st->focusDepthClears += p.focusDepthClears;
        if (!p.failed) ++st->ok[e];
    }
    ++g_testLive.passes;
    g_testLive.native = p.nativeUsed;
    g_testLive.copiedBack = p.copiedBack;
    g_testLive.copyIns = p.copyIns;
    g_testLive.clearFills = p.clearFills;
    g_testLive.msTargets = p.msTargets;
    g_testLive.colorSkips = p.colorSkips;
    g_testLive.sliceTargets = p.sliceTargets;
    g_testLive.sliceClears = p.sliceClears;
    g_testLive.focusDepthClears = p.focusDepthClears;
    g_testLive.otherDraws = p.otherDraws;
    g_testLive.composites = p.composites;
    g_testLive.otherTargets = p.failed ? 0 : p.otherTargets;
    if (!p.failed) {
        g_fwdOk[e] = g_frame;
        ++g_testLive.ok;
        NoteForwardPair(e);
    } else {
        g_testLive.why = p.why;
        FwdReason(e, p.why.c_str());
        if (g_fwdFails.First(p.why)) {
            Log("MVR forward: outer %s's pass left focus's forward to the focus group in frame %llu: %s (logged once "
                "per reason; draws %u, one view %u, paused %u times with %u draws)",
                kEye[e], (unsigned long long)g_frame, p.why.c_str(), p.draws, p.plainDraws, p.pauses, p.pausedDraws);
        }
    }
    ReleasePassRefs(p);
    p = Pass{};
}

// O3: the end of outer's CForwardRender. View 1's transparent objects go into focus's clones (the focus group then
// records its forward without objects), or the clones stay as CPhase3Render's pass left them and focus draws its own.
void TransparentEnd(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    const int e = p.eye & 1;
    for (FwdTStats* st : {&g_ts, &g_ttot}) ++st->passes[e];
    if (p.part == PartWait) {
        const unsigned half = p.halfDraws;
        p = Pass{};
        // The pair was never bound: focus records its own transparent objects.
        TransparentReason(e, half > 1 ? "low-resolution transparent objects" : "the forward color and depth not bound");
        return;
    }
    if (p.part == PartMvr) EndMvr(c, true);
    t_step = "the checks of the pass";
    const bool low = p.halfDraws > 1;
    if (low && !g_fwdTLate) {
        PassFailed(p, "low-resolution transparent objects (focus would miss them)");
        for (FwdTStats* st : {&g_ts, &g_ttot}) ++st->lowRes;
    }
    if (p.plainDraws) PassFailed(p, "draws with one view (VS or PS without the patch)");
    if (!p.failed) ForwardToClones(c);
    const double ms = NowMs() - p.t0;
    for (FwdTStats* st : {&g_ts, &g_ttot}) {
        st->ms[e] += ms;
        st->draws += p.draws;
        if (!p.failed) ++st->ok[e];
        st->native += p.nativeUsed;
        st->kept += p.keptIns;
        st->backSkips += p.backSkips;
        st->outSkips += p.outSkips;
        st->depthWritten += p.depthWritten;
        st->dsChecks += p.dsChecks;
        st->slices += p.sliceTargets;
        st->copyIns += p.copyIns;
        st->clearFills += p.clearFills;
        st->copiedBack += p.copiedBack;
    }
    ++g_testLive.transparentPasses;
    g_testLive.transparentKept = p.keptIns;
    g_testLive.transparentBackSkips = p.backSkips;
    g_testLive.transparentOutSkips = p.outSkips;
    g_testLive.transparentDepthWritten = p.depthWritten;
    if (!p.failed) {
        g_fwdTOk[e] = g_frame;
        g_fwdTLow[e] = low;
        for (FwdTStats* st : {&g_ts, &g_ttot}) {
            FwdTStats::Late& l = st->late[low];
            ++l.outer;
            l.outerColor += p.lateColorDraws;
            l.outerHalf += p.halfDraws;
        }
        ++g_testLive.transparentOk;
    } else {
        TransparentReason(e, p.why.c_str());
        static std::string last;
        if (p.why != last) {
            last = p.why;
            Log("MVR forward transparent: outer %s's CForwardRender left focus's transparent objects to the focus group "
                "in frame %llu: %s (logged once per reason; draws %u, one view %u, low-resolution %u)",
                kEye[e], (unsigned long long)g_frame, p.why.c_str(), p.draws, p.plainDraws, p.halfDraws);
        }
    }
    ReleasePassRefs(p);
    p = Pass{};
}

// Outer's live track pass: view 1's part of slice 1 of its colors (p.fw x p.fh, LtViewSize) into focus's map
// (FocusViewTarget, where the early run draws it; in mode 2 the comparison's textures, grabbed for its shot unless
// `grab` is false). The depth is not copied: only the pass itself tests against it. On the game's three-slice arrays
// view 1 drew into focus's slice of them (focus's clone): nothing to copy. g_ltDst: each color's texture and slice.
struct LtDst {
    ID3D11Resource* orig;
    ID3D11Texture2D* dst;
    UINT slice;  // of dst
};
LtDst g_ltDst[kMaxCopies];
int g_ltDstN = 0;
// Mode 2: a single texture like slice `slice` of `src` (bound as a target too: the last draw may run on it), with that
// slice in it. Null: not made.
ID3D11Texture2D* LtScratch(ID3D11DeviceContext* c, ComPtr<ID3D11Texture2D>& t, ID3D11Texture2D* src, UINT slice) {
    D3D11_TEXTURE2D_DESC d{};
    src->GetDesc(&d);
    d.ArraySize = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    d.MiscFlags = 0;
    d.CPUAccessFlags = 0;
    d.Usage = D3D11_USAGE_DEFAULT;
    if (t && !SameLayout(DescOf(t.Get()), d)) t.Reset();
    if (!t && FAILED(g_g.dev->CreateTexture2D(&d, nullptr, &t))) return nullptr;
    Internal in;
    clones::RawScope raw;
    c->CopySubresourceRegion(t.Get(), 0, 0, 0, 0, src, D3D11CalcSubresource(0, slice, d.MipLevels), nullptr);
    return t.Get();
}
void LtToClones(ID3D11DeviceContext* c, bool grab = true) {
    Pass& p = g_p;
    g_ltDstN = 0;
    struct Target {
        Copy* cp;
        ID3D11Texture2D* clone;
        UINT slice;  // focus's slice of the game's array (the clone), 0: a copy with view 1 in slice 1
    };
    Target ts[kMaxCopies];
    int n = 0;
    unsigned depths = 0;
    for (Copy& cp : g_copies) {
        if (!cp.used || !cp.filled || cp.tw != p.w || cp.th != p.h) continue;
        if (cp.depth) {
            ++depths;
            continue;
        }
        if (cp.desc.MipLevels != 1) return PassFailed(p, "a live track target with mips");
        if (cp.native) {
            const int fs = FocusSliceOfCopy(cp);
            if (!fs || fs != (int)SliceFor(cp))
                return PassFailed(p, "a live track target's array without focus's clone in view 1's slice");
            if (n < kMaxCopies) ts[n++] = {&cp, cp.arr.Get(), (UINT)fs};
            continue;
        }
        if (cp.slices != 2 || SliceFor(cp) != 1) return PassFailed(p, "a live track target in a slice array");
        ID3D11Texture2D* clone = FocusViewTarget(cp.orig);
        if (!clone) return PassFailed(p, "a live track target without a focus clone");
        D3D11_TEXTURE2D_DESC cd{};
        clone->GetDesc(&cd);
        if (cd.Width != p.fw || cd.Height != p.fh || cd.Format != cp.desc.Format || cd.SampleDesc.Count != 1 ||
            cd.ArraySize != 1 || cd.MipLevels != 1)
            return PassFailed(p, "a live track target's focus clone not at view 1's size or of another format");
        if (n < kMaxCopies) ts[n++] = {&cp, clone, 0};
    }
    if (!n) return PassFailed(p, "no outer-size live track color");
    if (g_ltMvr == 2) {  // diagnosis: into scratch textures, focus's clones stay the early run's
        if (n > kLtCmpTargets) return PassFailed(p, "more live track colors than the comparison holds");
        const int e = p.eye & 1;
        LtCompare& m = g_ltCmp;
        m.n[e] = 0;
        for (int k = 0; k < n; ++k) {
            // A copy's view 1 is the corner of slice 1 (the clone's size), focus's slice of an array the whole slice.
            ID3D11Texture2D* t = nullptr;
            if (ts[k].slice) {
                t = LtScratch(c, m.tex[e][k], ts[k].cp->arr.Get(), ts[k].slice);
            } else {
                D3D11_TEXTURE2D_DESC d{};
                ts[k].clone->GetDesc(&d);
                d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;  // the last draw may run on it
                d.MiscFlags = 0;
                d.CPUAccessFlags = 0;
                d.Usage = D3D11_USAGE_DEFAULT;
                ComPtr<ID3D11Texture2D>& s = m.tex[e][k];
                if (s && !SameLayout(DescOf(s.Get()), d)) s.Reset();
                if (s || SUCCEEDED(g_g.dev->CreateTexture2D(&d, nullptr, &s))) {
                    Internal in;
                    clones::RawScope raw;
                    const D3D11_BOX box{0, 0, 0, p.fw, p.fh, 1};
                    c->CopySubresourceRegion(s.Get(), 0, 0, 0, 0, ts[k].cp->arr.Get(), D3D11CalcSubresource(0, 1, 1),
                                             &box);
                    t = s.Get();
                }
            }
            if (!t) return PassFailed(p, "compare texture");
            m.orig[e][k] = ts[k].cp->orig;
            m.n[e] = k + 1;
            g_ltDst[g_ltDstN++] = {ts[k].cp->orig, t, 0};
            if (grab && m.shotFrame == g_frame) shots::Grab(c, t, e * 2 * kLtCmpTargets + 2 * k);
        }
        return;
    }
    {
        Internal in;
        clones::RawScope raw;  // outer's group: the bind fix would put the originals in place of focus's clones
        const D3D11_BOX box{0, 0, 0, p.fw, p.fh, 1};
        for (int k = 0; k < n; ++k) {
            if (!ts[k].slice)
                c->CopySubresourceRegion(ts[k].clone, 0, 0, 0, 0, ts[k].cp->arr.Get(), D3D11CalcSubresource(0, 1, 1),
                                         &box);
            g_ltDst[g_ltDstN++] = {ts[k].cp->orig, ts[k].clone, ts[k].slice};
        }
    }
    g_lts.mvrDepths += depths;
    g_ltot.mvrDepths += depths;
}

// Views on focus's map for the replay of the pass's last draw (LtLastDraw), made like the game's own view `like` (of
// slice `slice` of an array: the game's view of it sees slice 0); each entry holds its texture, so no address comes back
// for another texture while the view is kept.
struct LtView {
    ComPtr<ID3D11Texture2D> tex;
    bool srv = false;
    UINT slice = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11ShaderResourceView> sv;
};
std::vector<LtView> g_ltViews;
// Cleared at a frame start from this number on, not in between: LtLastDraw keeps views it got while it asks for more.
constexpr size_t kLtViewsMax = 32;
void TrimLtViews(bool clonesNew) {
    if (clonesNew || g_ltViews.size() >= kLtViewsMax) g_ltViews.clear();
}
void ResetLtViews() {
    g_ltViews.clear();
    g_ltDstN = 0;
}
ID3D11RenderTargetView* LtRtv(const LtDst& t, ID3D11RenderTargetView* like) {
    D3D11_RENDER_TARGET_VIEW_DESC d{};
    like->GetDesc(&d);
    if (d.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || d.Texture2D.MipSlice != 0) return nullptr;
    for (LtView& v : g_ltViews)
        if (!v.srv && v.tex.Get() == t.dst && v.slice == t.slice && v.fmt == d.Format) return v.rtv.Get();
    LtView v;
    v.tex = t.dst;
    v.slice = t.slice;
    v.fmt = d.Format;
    if (t.slice) {
        d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray = {0, t.slice, 1};
    }
    if (FAILED(g_g.dev->CreateRenderTargetView(t.dst, &d, &v.rtv))) return nullptr;
    g_ltViews.push_back(v);
    return g_ltViews.back().rtv.Get();
}
ID3D11ShaderResourceView* LtSrv(const LtDst& t, ID3D11ShaderResourceView* like) {
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    like->GetDesc(&d);
    if (d.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || d.Texture2D.MostDetailedMip != 0) return nullptr;
    for (LtView& v : g_ltViews)
        if (v.srv && v.tex.Get() == t.dst && v.slice == t.slice && v.fmt == d.Format) return v.sv.Get();
    LtView v;
    v.tex = t.dst;
    v.srv = true;
    v.slice = t.slice;
    v.fmt = d.Format;
    if (t.slice) {
        const UINT mips = d.Texture2D.MipLevels;
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray = {0, mips, t.slice, 1};
    }
    if (FAILED(g_g.dev->CreateShaderResourceView(t.dst, &d, &v.sv))) return nullptr;
    g_ltViews.push_back(v);
    return g_ltViews.back().sv.Get();
}
const LtDst* LtDstOf(ID3D11View* v) {
    if (!v) return nullptr;
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    for (int k = 0; k < g_ltDstN; ++k)
        if (g_ltDst[k].orig == r.Get()) return &g_ltDst[k];
    return nullptr;
}

void ReplayDraw(ID3D11DeviceContext* c, const DrawCall& d);  // below the draw detours

// Outer's live track pass at a draw that reads one of its targets (in the game its last draw: a blur of a mask drawn
// before it into another target, in screen space). At the game's size only: slice 1 of the colors goes into focus's
// map (on the game's three-slice arrays focus's slice is its map), the MVR part ends (slice 0 back, the game's views bound again, so outer's draw reads its fresh map) and the same
// draw runs once more on focus's map (its targets and the textures it reads from the pass). Null: focus's map is whole
// (p.ltDone); else why not (the early run draws it).
const char* LtLastDraw(ID3D11DeviceContext* c, const DrawCall* call) {
    Pass& p = g_p;
    if (p.ltDone) return "a second draw that reads a target of the pass";
    if (!call || call->kind == DrawCall::None) return "a draw that reads a target of the pass (no draw call to repeat)";
    if (p.fw != p.w || p.fh != p.h) return "a draw that reads a target of the pass (focus's map in a corner of slice 1)";
    {
        ID3D11DepthStencilView* ds = nullptr;
        c->OMGetRenderTargets(0, nullptr, &ds);
        if (ds) {
            ds->Release();
            return "a draw that reads a target of the pass with a depth target";
        }
    }
    LtToClones(c, false);
    if (p.failed) return "focus's map not copied before the draw that reads a target of the pass";
    EndMvr(c, true);
    if (p.failed) return "the MVR part did not end cleanly before the draw that reads a target of the pass";
    ID3D11RenderTargetView* rt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, nullptr);
    ID3D11ShaderResourceView* sv[kLtReadSlots] = {};
    c->PSGetShaderResources(0, kLtReadSlots, sv);
    ID3D11RenderTargetView* frt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11ShaderResourceView* fsv[kLtReadSlots] = {};
    const char* why = nullptr;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT && !why; ++i) {
        if (!rt[i]) continue;
        const LtDst* t = LtDstOf(rt[i]);
        frt[i] = t ? LtRtv(*t, rt[i]) : nullptr;
        if (!frt[i]) why = "the draw that reads a target of the pass writes a target without focus's map";
    }
    bool reads = false;
    for (UINT s = 0; s < kLtReadSlots && !why; ++s) {
        fsv[s] = sv[s];
        if (const LtDst* t = LtDstOf(sv[s])) {
            fsv[s] = LtSrv(*t, sv[s]);
            reads = true;
            if (!fsv[s]) why = "the draw that reads a target of the pass reads it through a view that cannot be made";
        }
    }
    if (!why && !reads) why = "the draw that reads a target of the pass reads it outside PS t0..t15";
    if (!why) {
        Internal in;
        clones::RawScope raw;
        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, frt, nullptr);
        c->PSSetShaderResources(0, kLtReadSlots, fsv);
        ReplayDraw(c, *call);
        c->PSSetShaderResources(0, kLtReadSlots, sv);
        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, nullptr);
        p.ltDone = true;
        if (g_ltMvr == 2 && g_ltCmp.shotFrame == g_frame)
            for (int k = 0; k < g_ltDstN && k < kLtCmpTargets; ++k)
                shots::Grab(c, g_ltDst[k].dst, (p.eye & 1) * 2 * kLtCmpTargets + 2 * k);
    }
    for (ID3D11RenderTargetView* v : rt)
        if (v) v->Release();
    for (ID3D11ShaderResourceView* v : sv)
        if (v) v->Release();
    return why;
}

// End of outer's live track pass: focus's map in its clones (the eye's early run then skipped), or the early run draws
// it.
void LtEnd(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    const int e = p.eye;
    if (p.part == PartWait) {
        p = Pass{};
        return LtReason(e, "outer's live track pass bound no target at the game's size");
    }
    if (p.four || p.fourMain || p.fourOuters) {
        FourLtEnd(c);
        ReleasePassRefs(p);
        p = Pass{};
        return;
    }
    if (p.part == PartMvr) EndMvr(c, true);
    if (p.lateDraws) PassFailed(p, "draws into an outer-size target after the MVR part");
    if (p.pausedDraws) PassFailed(p, "draws into targets of other sizes");
    if (p.plainDraws > p.pausedDraws) PassFailed(p, "draws with one view (VS or PS without the patch)");
    if (p.srvMisses) PassFailed(p, "a screen texture without focus's copy");
    if (!p.failed && !p.ltDone) LtToClones(c);
    const double ms = NowMs() - p.t0;
    for (LtStats* st : {&g_lts, &g_ltot}) {
        ++st->mvrPasses[e];
        st->mvrMs[e] += ms;
        st->mvrDraws += p.draws;
        st->mvrCopyIns += p.copyIns;
        st->mvrClearFills += p.clearFills;
        st->mvrCopiedBack += p.copiedBack;
        st->mvrSlices += p.sliceTargets;
        st->mvrPsPatched += p.psPatchedDraws;
        st->mvrPlain += p.plainDraws;
        if (!p.jitterKnown) ++st->mvrJitterUnknown;
        if (!p.failed) ++st->mvrOk[e];
    }
    ++g_testLt.passes;
    g_testLt.draws = p.draws;
    g_testLt.copyIns = p.copyIns;
    g_testLt.clearFills = p.clearFills;
    g_testLt.copiedBack = p.copiedBack;
    g_testLt.sliceTargets = p.sliceTargets;
    g_ltJit[e & 1] = LtJitter{g_frame, p.jitterKnown, {p.jit[0], p.jit[1]}};
    if (!p.failed) {
        if (g_ltMvr == 1) {
            g_ltMvrFrame[e] = g_frame;
            g_ltEarlyFrame[e] = g_frame;  // view 1 reads focus's map as after an early run (EarlyMapSrv)
        }
        ++g_testLt.ok;
    } else {
        g_testLt.why = p.why;
        LtReason(e, p.why.c_str());
        if (g_ltFails.First(p.why)) {
            Log("MVR live track: outer %s's CLiveTrackRender left focus's map to the early run in frame %llu: %s "
                "(logged once per reason; draws %u, one view %u)",
                kEye[e], (unsigned long long)g_frame, p.why.c_str(), p.draws, p.plainDraws);
        }
    }
    ReleasePassRefs(p);
    p = Pass{};
}

// End of outer L's forward pass (B9c): the corners are kept for the comparison after focus L's own forward pass.
void ForwardEnd(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    if (p.lt) return LtEnd(c);
    if (p.fwdT) return TransparentEnd(c);
    if (p.live) return LiveEnd(c);
    FwdShot& sh = g_fshot;
    if (p.part == PartWait) {
        p = Pass{};
        return FwdRefused("outer L's forward pass bound no target at the game's size");
    }
    if (p.part == PartMvr) EndMvr(c, true);
    if (p.lateDraws) PassFailed(p, "draws into an outer-size target after the MVR part");
    sh.outerDone = true;
    sh.ms = NowMs() - p.t0;
    sh.pass = p;
    sh.pass.slot3 = nullptr;
    sh.pass.psSlot3 = nullptr;
    sh.pass.masks.clear();
    sh.n = p.failed ? 0 : g_fwdN;
    if (sh.base >= 0)
        for (int k = 0; k < sh.n; ++k) shots::Grab(c, g_fwd[k].tex.Get(), sh.base + 2 * k + 1);
    ReleasePassRefs(p);
    p = Pass{};
}

// ---------------------------------------------------------------- the focus groups

// Outer UV of the focus window: x_o = (x_f - ox) / sx, u = (x + 1) / 2, v = (1 - y) / 2.
void WindowUv(const Stash& s, float origin[2], float scale[2]) {
    scale[0] = (float)(1 / s.sx);
    scale[1] = (float)(1 / s.sy);
    origin[0] = (float)((1 - 1 / s.sx - s.ox / s.sx) / 2);
    origin[1] = (float)((1 - 1 / s.sy + s.oy / s.sy) / 2);
}

// The texture focus draws a mask into: its clone, or the game's texture when it has none (the engine's, behind outer's
// clone in the corner layout).
ID3D11Texture2D* MaskTarget(ID3D11Resource* orig, ComPtr<ID3D11Texture2D>& hold) {
    if (ID3D11Texture2D* t = FocusClone(EngineOf(orig))) return t;
    if (ID3D11Resource* e = EngineOf(orig)) e->QueryInterface(IID_PPV_ARGS(&hold));
    return hold.Get();
}

// The focus group's run of its pass can go: the eye's stash of this frame fits its clones.
const char* Decide(int eye) {
    const Stash& s = g_stash[eye];
    const FocusState& f = g_focus[eye];
    if (g_shot.armed) return "shot frame (own pass for the comparison)";
    if (g_gbufWithFwd && g_mode == Mode::Skip && !g_forwardOn) return "the live forward is off (mvr_gbuffer_with_forward)";
    if (!s.valid || s.frame != g_frame) return "no stash from outer's pass in this frame";
    if (!f.projected || f.frame != g_frame) return "the focus group renders without the focus projection";
    if (!FocusSwapped() && !FocusAtGame()) return "the focus clones are not in";
    for (int k = 0; k < s.n; ++k) {
        ID3D11Texture2D* t = FocusTarget(s.g[k].orig);
        if (!t) return "a stashed target lost its focus clone";
        uint32_t sw = 0, sh = 0;  // B20 K5b: a slice clone, its corner in focus's size
        if (FocusSliceOf(s.g[k].orig, eye, &sw, &sh)) {
            if (sw != s.g[k].desc.Width || sh != s.g[k].desc.Height) return "a focus clone changed";
            continue;
        }
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        if (d.Width != s.g[k].desc.Width || d.Height != s.g[k].desc.Height || d.Format != s.g[k].desc.Format ||
            d.MipLevels != s.g[k].desc.MipLevels)
            return "a focus clone changed";
    }
    return nullptr;
}

uint64_t g_masksFilled[2] = {~0ull, ~0ull};  // the latest frame in which Fill wrote every sun mask of the eye's focus group

void Fill(ID3D11DeviceContext* c, int eye, bool depth = true) {
    Stash& s = g_stash[eye];
    bool failed = false;
    const gpu::Span span = eye ? gpu::FillR : gpu::FillL;
    gpu::SpanBegin(span);
    Internal in;
    for (int k = 0; k < s.n; ++k) {
        if (s.g[k].depth && !depth) continue;
        if (ID3D11Texture2D* t = FocusTarget(s.g[k].orig)) {
            if (s.g[k].direct) {
                // B15: the pass wrote it already (B20 K5b: or focus reads it in its slice)
            } else if (const int fs = FocusSliceOf(s.g[k].orig, eye)) {
                clones::RawScope raw;  // B20 K5b: into the corner of focus's slice of the engine's array
                c->CopySubresourceRegion(t, D3D11CalcSubresource(0, (UINT)fs, 1), 0, 0, 0, s.g[k].tex.Get(), 0,
                                         nullptr);
            } else {
                c->CopyResource(t, s.g[k].tex.Get());
            }
            // B20 K4: also the engine's texture (focus at the game's size: an identity focus clone gets a twin)
            NoteOrig(s.g[k].orig);
        } else {
            failed = true;
        }
    }
    float origin[2], scale[2];
    WindowUv(s, origin, scale);
    for (int q = 0; q < s.nm; ++q) {
        StashM& m = s.m[q];
        ComPtr<ID3D11Texture2D> hold;
        ID3D11Texture2D* t = MaskTarget(m.orig, hold);
        if (!t) {
            failed = true;
            continue;
        }
        if (m.rtvFor != t || !m.rtv) {
            m.rtv.Reset();
            D3D11_RENDER_TARGET_VIEW_DESC rv{};
            rv.Format = m.fmt;
            rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            if (FAILED(g_g.dev->CreateRenderTargetView(t, &rv, &m.rtv))) {
                failed = true;
                continue;
            }
            m.rtvFor = t;
        }
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        MaskPass(c, m.srv.Get(), m.rtv.Get(), d.Width, d.Height, origin, scale);
        NoteOrig(m.orig);  // B20 K4: the game's own texture too (an identity focus clone)
        ++g_st.masks;
        ++g_tot.masks;
    }
    gpu::SpanEnd(span);
    if (s.nm && !failed) g_masksFilled[eye] = g_frame;
    ++g_st.fills;
    ++g_tot.fills;
    ++g_test.fills;
    if (failed) {
        ++g_st.fillFailures;
        ++g_tot.fillFailures;
        ++g_test.failures;
    }
}

// ---------------------------------------------------------------- the shot (eye L)

void ShotOuter(ID3D11DeviceContext* c) {
    Shot& sh = g_shot;
    sh.outerDone = true;
    const Stash& s = g_stash[0];
    sh.n = s.valid ? s.n : 0;
    sh.nm = s.valid ? s.nm : 0;
    if (sh.base < 0) return;
    for (int k = 0; k < sh.n; ++k) shots::Grab(c, s.g[k].tex.Get(), sh.base + 2 * k + 1);
}

// Before focus L's own pass in the shot frame: the masks as the module would fill them, at the focus masks' size.
void ShotFocusBefore(ID3D11DeviceContext* c) {
    Shot& sh = g_shot;
    sh.focusBefore = true;
    Stash& s = g_stash[0];
    if (!sh.outerDone || !s.valid || s.frame != g_frame) return;
    float origin[2], scale[2];
    WindowUv(s, origin, scale);
    for (int q = 0; q < sh.nm; ++q) {
        StashM& m = s.m[q];
        ComPtr<ID3D11Texture2D> hold;
        ID3D11Texture2D* t = MaskTarget(m.orig, hold);
        if (!t) continue;
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        d.MiscFlags = 0;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = m.fmt;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11RenderTargetView> rtv;
        if (FAILED(g_g.dev->CreateTexture2D(&d, nullptr, &sh.mask[q])) ||
            FAILED(g_g.dev->CreateRenderTargetView(sh.mask[q].Get(), &rv, &rtv)))
            continue;
        MaskPass(c, m.srv.Get(), rtv.Get(), d.Width, d.Height, origin, scale);
        if (sh.base >= 0) shots::Grab(c, sh.mask[q].Get(), sh.base + 2 * (kMaxTargets + q) + 1);
    }
}

ComPtr<ID3D11Texture2D> StagingOf(ID3D11DeviceContext* c, ID3D11Texture2D* t) {
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> s;
    if (FAILED(g_g.dev->CreateTexture2D(&d, nullptr, &s))) return nullptr;
    Internal in;
    c->CopySubresourceRegion(s.Get(), 0, 0, 0, 0, t, 0, nullptr);
    return s;
}

// A shot's R16G16B16A16 target (normal/stencil of the game's TAA; channel 3 high byte = class, 0x88 displays and
// mirrors, 0x86 the player's car): focus's own vs ours per channel, and the classes of the pixels that differ.
void CompareRgba16(ID3D11DeviceContext* c, int k, ID3D11Texture2D* own, ID3D11Texture2D* ours) {
    const ComPtr<ID3D11Texture2D> a = StagingOf(c, own), b = StagingOf(c, ours);
    if (!a || !b) return;
    D3D11_TEXTURE2D_DESC d{};
    a->GetDesc(&d);
    D3D11_MAPPED_SUBRESOURCE ma{}, mb{};
    if (FAILED(c->Map(a.Get(), 0, D3D11_MAP_READ, 0, &ma))) return;
    if (FAILED(c->Map(b.Get(), 0, D3D11_MAP_READ, 0, &mb))) {
        c->Unmap(a.Get(), 0);
        return;
    }
    uint64_t ch[4] = {}, any = 0, cls = 0;
    std::vector<uint32_t> byOwn(256), byOurs(256), total(256);
    for (UINT y = 0; y < d.Height; ++y) {
        const uint16_t* ra = (const uint16_t*)((const uint8_t*)ma.pData + (size_t)y * ma.RowPitch);
        const uint16_t* rb = (const uint16_t*)((const uint8_t*)mb.pData + (size_t)y * mb.RowPitch);
        for (UINT x = 0; x < d.Width; ++x) {
            bool off = false;
            for (int i = 0; i < 4; ++i)
                if (ra[x * 4 + i] != rb[x * 4 + i]) {
                    ++ch[i];
                    off = true;
                }
            const uint32_t ca = ra[x * 4 + 3] >> 8, cb = rb[x * 4 + 3] >> 8;
            ++total[ca];
            any += off;
            if (ca != cb) {
                ++cls;
                ++byOwn[ca];
                ++byOurs[cb];
            }
        }
    }
    c->Unmap(a.Get(), 0);
    c->Unmap(b.Get(), 0);
    auto top = [&](const std::vector<uint32_t>& v) {
        std::vector<int> idx(256);
        for (int i = 0; i < 256; ++i) idx[i] = i;
        std::sort(idx.begin(), idx.end(), [&](int x, int y) { return v[x] > v[y]; });
        std::string out;
        for (int i = 0; i < 6 && v[idx[i]]; ++i) {
            char t[48];
            snprintf(t, sizeof(t), "%s0x%02X %u (of %u)", out.empty() ? "" : ", ", idx[i], v[idx[i]], total[idx[i]]);
            out += t;
        }
        return out.empty() ? std::string("none") : out;
    };
    const double px = (double)d.Width * d.Height / 100.0;
    Log("MVR G-buffer shot: target %d (R16G16B16A16) focus L own vs from outer L: pixels off %.3f%%; per channel "
        "%.3f / %.3f / %.3f / %.3f %%; class (channel 3 high byte) off %.3f%%, by focus's own class: %s; by ours: %s", k,
        any / px, ch[0] / px, ch[1] / px, ch[2] / px, ch[3] / px, cls / px, top(byOwn).c_str(), top(byOurs).c_str());
}

// A shot's depth target, bit for bit: focus's own vs ours (float steps; ours farther = larger, the far plane 1).
// `what`: the line's start ("MVR G-buffer shot: target 3"), `fix`: how ours was made, `pass`: its jitter.
void CompareDepth(ID3D11DeviceContext* c, const char* what, const char* fix, ID3D11Texture2D* own, ID3D11Texture2D* ours,
                  const Pass& pass) {
    const ComPtr<ID3D11Texture2D> a = StagingOf(c, own), b = StagingOf(c, ours);
    if (!a || !b) return;
    D3D11_TEXTURE2D_DESC d{};
    a->GetDesc(&d);
    D3D11_MAPPED_SUBRESOURCE ma{}, mb{};
    if (FAILED(c->Map(a.Get(), 0, D3D11_MAP_READ, 0, &ma))) return;
    if (FAILED(c->Map(b.Get(), 0, D3D11_MAP_READ, 0, &mb))) {
        c->Unmap(a.Get(), 0);
        return;
    }
    uint64_t same = 0, farther = 0, nearer = 0, far1 = 0, bucket[6] = {};  // |steps| 1, 2-4, 5-16, 17-64, 65-1024, more
    int64_t maxFar = 0, maxNear = 0;
    // A systematic shift of ours (px): ours - own ~ g . delta over smooth surfaces (least squares; g = own's central
    // gradient per pixel, pixels whose one-sided differences disagree, silhouettes, are left out).
    double sxx = 0, sxy = 0, syy = 0, sxd = 0, syd = 0, sdd = 0;
    uint64_t fitN = 0;
    auto ownAt = [&](UINT x, UINT y) {
        return *(const float*)((const uint8_t*)ma.pData + (size_t)y * ma.RowPitch + x * 4);
    };
    for (UINT y = 1; y + 1 < d.Height; ++y)
        for (UINT x = 1; x + 1 < d.Width; ++x) {
            const float o = ownAt(x, y), l = ownAt(x - 1, y), r = ownAt(x + 1, y), u = ownAt(x, y - 1),
                        dn = ownAt(x, y + 1);
            if (o >= 1 || l >= 1 || r >= 1 || u >= 1 || dn >= 1) continue;
            const double ax = r - o, bx = o - l, ay = dn - o, by = o - u;
            if (std::fabs(ax - bx) > 0.5 * (std::fabs(ax) + std::fabs(bx)) + 1e-7 ||
                std::fabs(ay - by) > 0.5 * (std::fabs(ay) + std::fabs(by)) + 1e-7)
                continue;
            const double gx = 0.5 * (ax + bx), gy = 0.5 * (ay + by);
            const double dd = (double)*(const float*)((const uint8_t*)mb.pData + (size_t)y * mb.RowPitch + x * 4) - o;
            if (std::fabs(dd) > 4 * (std::fabs(gx) + std::fabs(gy)) + 1e-6) continue;
            sxx += gx * gx;
            sxy += gx * gy;
            syy += gy * gy;
            sxd += gx * dd;
            syd += gy * dd;
            sdd += dd * dd;
            ++fitN;
        }
    const double det = sxx * syy - sxy * sxy;
    const double shx = det > 0 ? (sxd * syy - syd * sxy) / det : 0, shy = det > 0 ? (syd * sxx - sxd * sxy) / det : 0;
    const double resid = fitN ? std::sqrt(std::max(0.0, (sdd - shx * sxd - shy * syd) / fitN)) : 0;
    const double rms = fitN ? std::sqrt(sdd / fitN) : 0;
    for (UINT y = 0; y < d.Height; ++y) {
        const int32_t* ra = (const int32_t*)((const uint8_t*)ma.pData + (size_t)y * ma.RowPitch);
        const int32_t* rb = (const int32_t*)((const uint8_t*)mb.pData + (size_t)y * mb.RowPitch);
        for (UINT x = 0; x < d.Width; ++x) {
            const int64_t steps = (int64_t)rb[x] - ra[x];  // positive floats order as their bits
            if (ra[x] == 0x3F800000) ++far1;
            if (!steps) {
                ++same;
                continue;
            }
            if (steps > 0) {
                ++farther;
                maxFar = std::max(maxFar, steps);
            } else {
                ++nearer;
                maxNear = std::max(maxNear, -steps);
            }
            const int64_t m = steps < 0 ? -steps : steps;
            ++bucket[m <= 1 ? 0 : m <= 4 ? 1 : m <= 16 ? 2 : m <= 64 ? 3 : m <= 1024 ? 4 : 5];
        }
    }
    c->Unmap(a.Get(), 0);
    c->Unmap(b.Get(), 0);
    const double px = (double)d.Width * d.Height / 100.0;
    Log("%s (depth, %s) focus L own vs ours, bit for bit: same %.3f%%, ours "
        "farther %.3f%% (max %lld steps), nearer %.3f%% (max %lld); |steps| 1: %.3f%%, 2-4: %.3f%%, 5-16: %.3f%%, 17-64: "
        "%.3f%%, 65-1024: %.3f%%, more: %.3f%%; far plane in focus's own %.2f%%",
        what, fix, same / px, farther / px, (long long)maxFar, nearer / px, (long long)maxNear, bucket[0] / px,
        bucket[1] / px, bucket[2] / px, bucket[3] / px, bucket[4] / px, bucket[5] / px, far1 / px);
    Log("%s: ours - own fitted as own's slope times a shift over %llu smooth pixels: shift "
        "(%.4f, %.4f) px (ours = own sampled there), rms %.3g, left after the shift %.3g; the pass's jitter offset "
        "(%.4f, %.4f), M %s",
        what, (unsigned long long)fitN, shx, shy, rms, resid, pass.jit[0], pass.jit[1],
        pass.jitterKnown ? "moved to focus's own" : "with outer's jitter");
}

// A color texel as linear floats (R11G11B10_FLOAT, R16G16B16A16_FLOAT, R8G8B8A8); false: format not read.
float HalfToFloat(uint16_t h) {
    const uint32_t e = (h >> 10) & 0x1F, m = h & 0x3FF;
    const float sign = (h & 0x8000) ? -1.0f : 1.0f;
    if (e == 0) return sign * std::ldexp((float)m, -24);
    if (e == 31) return m ? NAN : sign * INFINITY;
    return sign * std::ldexp((float)(m | 0x400), (int)e - 25);
}
float SmallFloat(uint32_t v, int mbits) {  // unsigned 5-bit exponent, mbits mantissa (R11G11B10)
    const uint32_t m = v & ((1u << mbits) - 1), e = v >> mbits;
    if (e == 0) return std::ldexp((float)m, -14 - mbits);
    if (e == 31) return m ? NAN : INFINITY;
    return std::ldexp((float)(m | (1u << mbits)), (int)e - 15 - mbits);
}
bool Texel(DXGI_FORMAT f, const uint8_t* row, UINT x, float out[3]) {
    switch (f) {
    case DXGI_FORMAT_R11G11B10_FLOAT: {
        uint32_t v;
        memcpy(&v, row + 4 * x, 4);
        out[0] = SmallFloat(v & 0x7FF, 6);
        out[1] = SmallFloat((v >> 11) & 0x7FF, 6);
        out[2] = SmallFloat(v >> 22, 5);
        return true;
    }
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: {
        uint16_t h[4];
        memcpy(h, row + 8 * x, 8);
        for (int i = 0; i < 3; ++i) out[i] = HalfToFloat(h[i]);
        return true;
    }
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        for (int i = 0; i < 3; ++i) out[i] = row[4 * x + i] / 255.0f;
        return true;
    default: return false;
    }
}

// A shot's color target: focus's own vs ours, relative to the brighter of the two (plus 2% of own's mean luminance, so
// dark pixels do not count small absolute steps), and where the differences lie (64 x 64 blocks).
void CompareColor(ID3D11DeviceContext* c, const char* what, ID3D11Texture2D* own, ID3D11Texture2D* ours) {
    const ComPtr<ID3D11Texture2D> a = StagingOf(c, own), b = StagingOf(c, ours);
    if (!a || !b) return;
    D3D11_TEXTURE2D_DESC d{};
    a->GetDesc(&d);
    float probe[3];
    const uint8_t zero[16] = {};
    if (!Texel(d.Format, zero, 0, probe)) {
        Log("%s: format %d not compared (the PNG pair still is)", what, (int)d.Format);
        return;
    }
    D3D11_MAPPED_SUBRESOURCE ma{}, mb{};
    if (FAILED(c->Map(a.Get(), 0, D3D11_MAP_READ, 0, &ma))) return;
    if (FAILED(c->Map(b.Get(), 0, D3D11_MAP_READ, 0, &mb))) {
        c->Unmap(a.Get(), 0);
        return;
    }
    auto luma = [](const float v[3]) { return 0.2126f * v[0] + 0.7152f * v[1] + 0.0722f * v[2]; };
    double sumOwn = 0;
    uint64_t finite = 0;
    for (UINT y = 0; y < d.Height; ++y) {
        const uint8_t* ra = (const uint8_t*)ma.pData + (size_t)y * ma.RowPitch;
        for (UINT x = 0; x < d.Width; ++x) {
            float va[3];
            Texel(d.Format, ra, x, va);
            const float l = luma(va);
            if (std::isfinite(l)) {
                sumOwn += l;
                ++finite;
            }
        }
    }
    const double meanOwn = finite ? sumOwn / finite : 0;
    const float floorV = (float)(0.02 * meanOwn) + 1e-6f;
    constexpr UINT kBlock = 64;
    const UINT bw = (d.Width + kBlock - 1) / kBlock, bh = (d.Height + kBlock - 1) / kBlock;
    std::vector<uint32_t> blocks((size_t)bw * bh);
    uint64_t same = 0, over[3] = {}, nanOwn = 0, nanOurs = 0;
    double sumAbs = 0, sumSigned = 0;
    for (UINT y = 0; y < d.Height; ++y) {
        const uint8_t* ra = (const uint8_t*)ma.pData + (size_t)y * ma.RowPitch;
        const uint8_t* rb = (const uint8_t*)mb.pData + (size_t)y * mb.RowPitch;
        const size_t texel = d.Format == DXGI_FORMAT_R11G11B10_FLOAT || d.Format >= DXGI_FORMAT_R8G8B8A8_TYPELESS ? 4 : 8;
        for (UINT x = 0; x < d.Width; ++x) {
            if (!memcmp(ra + texel * x, rb + texel * x, texel)) {
                ++same;
                continue;
            }
            float va[3], vb[3];
            Texel(d.Format, ra, x, va);
            Texel(d.Format, rb, x, vb);
            const float la = luma(va), lb = luma(vb);
            if (!std::isfinite(la)) ++nanOwn;
            if (!std::isfinite(lb)) ++nanOurs;
            if (!std::isfinite(la) || !std::isfinite(lb)) continue;
            float rel = 0;
            for (int i = 0; i < 3; ++i)
                rel = std::max(rel, std::fabs(va[i] - vb[i]) / (std::max(std::fabs(va[i]), std::fabs(vb[i])) + floorV));
            if (rel > 0.01f) ++over[0];
            if (rel > 0.05f) {
                ++over[1];
                ++blocks[(size_t)(y / kBlock) * bw + x / kBlock];
            }
            if (rel > 0.25f) ++over[2];
            sumAbs += std::fabs(lb - la);
            sumSigned += lb - la;
        }
    }
    c->Unmap(a.Get(), 0);
    c->Unmap(b.Get(), 0);
    std::vector<size_t> idx(blocks.size());
    for (size_t i = 0; i < idx.size(); ++i) idx[i] = i;
    std::sort(idx.begin(), idx.end(), [&](size_t x, size_t y) { return blocks[x] > blocks[y]; });
    std::string worst;
    for (size_t i = 0; i < idx.size() && i < 6 && blocks[idx[i]]; ++i) {
        char t[64];
        snprintf(t, sizeof(t), "%s(%u, %u) %.1f%%", worst.empty() ? "" : ", ", (unsigned)(idx[i] % bw) * kBlock,
                 (unsigned)(idx[i] / bw) * kBlock, blocks[idx[i]] * 100.0 / (kBlock * kBlock));
        worst += t;
    }
    const double px = (double)d.Width * d.Height / 100.0, n = (double)d.Width * d.Height;
    Log("%s (%ux%u fmt %d) focus L own vs ours: bit for bit same %.3f%%; relative difference > 1%% %.3f%%, > 5%% %.3f%%, "
        "> 25%% %.3f%%; luminance: own's mean %.4g, mean |ours - own| %.4g (%.2f%% of the mean), mean ours - own %.4g; "
        "NaN or infinity own %llu, ours %llu; 64 x 64 blocks with the most pixels > 5%% (x, y of the corner): %s",
        what, d.Width, d.Height, (int)d.Format, same / px, over[0] / px, over[1] / px, over[2] / px, meanOwn, sumAbs / n,
        meanOwn > 0 ? 100.0 * sumAbs / n / meanOwn : 0.0, sumSigned / n, (unsigned long long)nanOwn,
        (unsigned long long)nanOurs, worst.empty() ? "none" : worst.c_str());
}

// After focus L's own pass: its targets.
// B20 K5b: the corner of focus's slice of an engine array as a texture like `d` (null: not a slice clone or no copy).
ComPtr<ID3D11Texture2D> SliceCorner(ID3D11DeviceContext* c, ID3D11Resource* orig, int eye, const D3D11_TEXTURE2D_DESC& d) {
    ComPtr<ID3D11Texture2D> out;
    uint32_t w = 0, h = 0;
    const int fs = FocusSliceOf(orig, eye, &w, &h);
    ID3D11Texture2D* arr = fs ? FocusTarget(orig) : nullptr;
    if (!arr || (d.BindFlags & D3D11_BIND_DEPTH_STENCIL)) return out;
    D3D11_TEXTURE2D_DESC cd = d;
    cd.ArraySize = 1;
    cd.MipLevels = 1;
    cd.MiscFlags = 0;
    if (FAILED(g_g.dev->CreateTexture2D(&cd, nullptr, &out))) return out;
    D3D11_TEXTURE2D_DESC ad{};
    arr->GetDesc(&ad);
    const D3D11_BOX box{0, 0, 0, w, h, 1};
    Internal in;
    clones::RawScope raw;
    c->CopySubresourceRegion(out.Get(), 0, 0, 0, 0, arr, D3D11CalcSubresource(0, (UINT)fs, ad.MipLevels), &box);
    return out;
}

void ShotFocusAfter(ID3D11DeviceContext* c) {
    Shot& sh = g_shot;
    sh.focusDone = true;
    const Stash& s = g_stash[0];
    for (int k = 0; k < sh.n; ++k) {
        // B20 K2: the engine's texture with focus at the game's size; B20 K5b: the corner of focus L's slice of it
        ComPtr<ID3D11Texture2D> corner = SliceCorner(c, s.g[k].orig, 0, s.g[k].desc);
        ID3D11Texture2D* t = corner ? corner.Get() : FocusSliceOf(s.g[k].orig, 0) ? nullptr : FocusTarget(s.g[k].orig);
        const DXGI_FORMAT f = s.g[k].desc.Format;
        if (t && s.g[k].tex && f >= DXGI_FORMAT_R16G16B16A16_TYPELESS && f <= DXGI_FORMAT_R16G16B16A16_SINT)
            CompareRgba16(c, k, t, s.g[k].tex.Get());
        if (t && s.g[k].tex && s.g[k].depth && (f == DXGI_FORMAT_R32_TYPELESS || f == DXGI_FORMAT_D32_FLOAT)) {
            char what[48], fix[96];
            snprintf(what, sizeof(what), "MVR G-buffer shot: target %d", k);
            float slope = 0;
            memcpy(&slope, &g_g.depthCbData[1], sizeof(slope));
            snprintf(fix, sizeof(fix), "bias %u steps + %.3f px of slope%s", g_g.depthCbData[0], slope,
                     g_g.depthCbData[4] ? ", 3 x 3 farthest" : "");
            CompareDepth(c, what, fix, t, s.g[k].tex.Get(), g_shot.pass);
        }
        const D3D11_TEXTURE2D_DESC& d = s.g[k].desc;
        snprintf(g_shotLabels[k], sizeof(g_shotLabels[k]), "MVR G-buffer %d (%ux%u fmt %d%s): focus L vs from outer L", k,
                 d.Width, d.Height, (int)d.Format, s.g[k].depth ? ", depth" : "");
        if (t && sh.base >= 0) shots::Grab(c, t, sh.base + 2 * k);
    }
    for (int q = 0; q < sh.nm; ++q) {
        ComPtr<ID3D11Texture2D> hold;
        ID3D11Texture2D* t = MaskTarget(s.m[q].orig, hold);
        D3D11_TEXTURE2D_DESC d{};
        if (t) t->GetDesc(&d);
        snprintf(g_shotLabels[kMaxTargets + q], sizeof(g_shotLabels[0]),
                 "MVR mask %d (%ux%u fmt %d): focus L vs outer L's in the window", q, d.Width, d.Height, (int)s.m[q].fmt);
        if (t && sh.base >= 0) shots::Grab(c, t, sh.base + 2 * (kMaxTargets + q));
    }
    ReportShot();
}


void ReportShot() {
    Shot& sh = g_shot;
    if (!sh.armed || sh.reported) return;
    sh.reported = true;
    const Pass& p = sh.pass;
    if (!sh.outerDone) {
        Log("MVR G-buffer shot (frame %llu): no comparison (outer L's pass did not run with MVR in the shot frame)",
            (unsigned long long)sh.frame);
        return;
    }
    std::string pl;
    for (const auto& [sum, n] : sh.plain) {
        char b[80];
        snprintf(b, sizeof(b), "%s%s x%u", pl.empty() ? "" : ", ", sum.empty() ? "(not seen by the patch)" : sum.c_str(),
                 n);
        pl += b;
    }
    const std::string state = p.failed ? "FAILED: " + p.why : "ok";
    Log("MVR G-buffer shot (frame %llu): outer L's pass %s; %d outer-size target(s) stashed, %d mask(s); binds %u "
        "(tail %u), clears %u, map failures %u, mixed binds %u, late binds %u; VS sets patched %u, unpatched %u%s%s; "
        "draws %u (with one view %u); slot 3 rebinds %u (game buffers %u); copied back %u; SetMultiViewMode failures %u",
        (unsigned long long)sh.frame, state.c_str(), sh.n, sh.nm, p.binds, p.tailBinds, p.clears, p.mapFailures,
        p.mixed, p.lateBinds, p.patchedSets, p.plainSets, pl.empty() ? "" : ": ", pl.c_str(), p.draws, p.plainDraws,
        p.cbRebinds, p.cbGame, p.copiedBack, p.viewsFailures);
    const char* jit = p.jitterKnown ? "moved to focus's own" : Cfg().mvrJitterFix ? "UNKNOWN (outer's kept)"
                                                                                  : "outer's (mvr_jitter_fix=0)";
    Log("MVR G-buffer shot: view 1 = focus L in the corner %u x %u of %u x %u%s; jitter %s (offset %.4f, %.4f); M rows "
        "[%.6f 0 0 %.6f] [0 %.6f 0 %.6f]; focus L ran its own pass for the comparison: %s",
        p.fw, p.fh, p.sw, p.sh, p.corner ? " (corner layout: view 0 = outer in its corner of slice 0)" : "", jit, p.jit[0], p.jit[1], p.rows[0][0], p.rows[0][3], p.rows[1][1], p.rows[1][3],
        sh.focusDone ? "yes" : "NO");
}

// After focus L's own CPhase3Render in a forward test shot frame: its targets vs the corners of outer L's view 1.
void ReportForward();
void ShotForwardFocus(ID3D11DeviceContext* c) {
    FwdShot& sh = g_fshot;
    sh.focusDone = true;
    for (int k = 0; k < sh.n; ++k) {
        const StashG& g = g_fwd[k];
        ID3D11Texture2D* t = FocusSliceOf(g.orig, 0) ? nullptr : FocusClone(g.orig);  // B12 step 5: no texture
        const D3D11_TEXTURE2D_DESC& d = g.desc;
        snprintf(g_fwdLabels[k], sizeof(g_fwdLabels[k]), "MVR forward %d (%ux%u fmt %d%s): focus L vs view 1 of outer L", k,
                 d.Width, d.Height, (int)d.Format, g.depth ? ", depth" : "");
        if (!t) {
            Log("MVR forward test shot: target %d lost its focus clone", k);
            continue;
        }
        char what[48];
        snprintf(what, sizeof(what), "MVR forward test shot: target %d", k);
        const DXGI_FORMAT f = d.Format;
        if (g.depth && (f == DXGI_FORMAT_R32_TYPELESS || f == DXGI_FORMAT_D32_FLOAT))
            CompareDepth(c, what, "as MVR drew it", t, g.tex.Get(), sh.pass);
        else if (!g.depth)
            CompareColor(c, what, t, g.tex.Get());
        if (sh.base >= 0) shots::Grab(c, t, sh.base + 2 * k);
    }
    ReportForward();
}

void ReportForward() {
    FwdShot& sh = g_fshot;
    if (!sh.armed || sh.reported) return;
    sh.reported = true;
    if (!sh.outerDone) {
        Log("MVR forward test shot (frame %llu): no comparison: %s", (unsigned long long)sh.frame,
            sh.why.empty() ? "outer L's CPhase3Render did not run in the shot frame" : sh.why.c_str());
        return;
    }
    const Pass& p = sh.pass;
    const std::string state = p.failed ? "FAILED: " + p.why : "ok";
    Log("MVR forward test shot (frame %llu): outer L's CPhase3Render with MVR %s, %.3f ms; %d outer-size target(s) "
        "stashed; binds %u (tail %u, draws there into outer-size targets %u), clears %u, copy-ins %u, map failures %u; "
        "draws %u, with one view %u (VS unpatched %u, PS refused %u, PS not made through the patch %u); patched PS "
        "draws %u (PS slot 3 rebinds %u, screen textures without a focus clone %u); VS sets patched %u, unpatched %u; "
        "VS slot 3 rebinds %u (game buffers %u); copied back %u; SetMultiViewMode failures %u; focus L's own forward pass "
        "for the comparison: %s; paused at binds of other sizes %u times (draws there %u, clears %u)",
        (unsigned long long)sh.frame, state.c_str(), sh.ms, sh.n, p.binds, p.tailBinds, p.lateDraws, p.clears,
        p.copyIns, p.mapFailures, p.draws, p.plainDraws, p.vsPlainDraws, p.psOriginalDraws, p.psUnknownDraws,
        p.psPatchedDraws, p.psCbRebinds, p.srvMisses, p.patchedSets, p.plainSets, p.cbRebinds, p.cbGame, p.copiedBack,
        p.viewsFailures, sh.focusDone ? "yes" : "NO", p.pauses, p.pausedDraws, p.pausedClears);
    float r[dxbc::kMvrPsRows][4];
    PsRows(p, r);
    const char* jit = p.jitterKnown ? "moved to focus's own" : Cfg().mvrJitterFix ? "UNKNOWN (outer's kept)"
                                                                                  : "outer's (mvr_jitter_fix=0)";
    Log("MVR forward test shot: view 1 = focus L in the corner %u x %u of %u x %u; jitter %s (offset %.4f, %.4f); M rows "
        "[%.6f 0 0 %.6f] [0 %.6f 0 %.6f]; PS rows: screen inputs S (%.6f, %.6f) O (%.6f, %.6f) with the game's screen "
        "UV scale taken as 1, UV scale (%.6f, %.6f)",
        p.fw, p.fh, p.w, p.h, jit, p.jit[0], p.jit[1], p.rows[0][0], p.rows[0][3], p.rows[1][1], p.rows[1][3], r[0][0],
        r[0][1], r[0][2], r[0][3], r[1][0], r[1][1]);
}

// ---------------------------------------------------------------- task map (shot frame)

struct TaskMap {
    bool on = false, detail = false;
    char group[16] = "", name[48] = "";
    unsigned draws = 0, binds = 0, clears = 0;
    ID3D11Resource* seen[10] = {};  // only compared
    int nseen = 0;
    bool more = false;
    std::string targets;
    // detail: distinct (slot, resource) of the PS shader resources and constant buffers at the draws
    std::vector<std::pair<UINT, void*>> srvs, cbs;
    bool srvMore = false;
    // S1 probe (TaskMapOn and the functions after it)
    DWORD tid = 0;
    std::string events;
    bool eventsMore = false;
    struct Vp {
        float w, h;
        void* caller;
        unsigned n;
    };
    std::vector<Vp> vps;
    bool vpMore = false;
    unsigned postColor = 0;   // draws into the TAA draw's color source after that draw
    void* postDsv = nullptr;  // the depth target of the first of them (only compared)
    bool postDsvMixed = false;
    std::string sizesBegin;
    // O3: a mapped CForwardRender (detail) is listed per target bind: what its draws would need to draw view 1.
    struct Seg {
        unsigned first = 0;     // the task's draw count at the bind
        std::string targets;    // rt/ds: size, format, samples, id
        void* res[9] = {};      // the bound originals (only compared): rt 0..7, ds
        unsigned draws = 0;
        unsigned ps[4] = {};    // mvrps::Kind: unknown, patched, not needed, original
        unsigned vsPlain = 0;   // VS without the MVR patch (one view only)
        unsigned selfReads = 0; // a PS shader resource is a bound target
        unsigned screenOther = 0;  // draws with a target-size PS texture outside the patch's slots
        std::string tex;        // distinct target-size (or half) PS textures: slot, size, format, id, "!" = not patched
        unsigned ntex = 0;
    };
    bool fwd = false;
    std::vector<Seg> segs;
    bool segMore = false;
};
TaskMap g_map;

// S1 probe, frame-wide: the last TAA resolve draw's color source and linear depth (originals, only compared), the
// engine sizes after the previous mapped task, events outside a mapped task in this frame.
std::atomic<bool> g_s1Frame{false};
std::atomic<bool> g_s1Fault{false};
void* g_s1Color = nullptr;
void* g_s1Depth = nullptr;
std::string g_s1Sizes;
std::atomic<int> g_s1Loose{0};

template <class F>
void S1Protect(const char* where, F&& f) {
    if (g_s1Fault.load(std::memory_order_relaxed)) return;
    unsigned long code = 0;
    __try {
        f();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        g_s1Fault = true;
        Log("MVR task map S1: exception 0x%08lX (%s); the S1 probe is off for this session", code, where);
    }
}

// "AMS2AVX.exe+0x..." (or another module's name) of a code address.
std::string CodeAt(void* p) {
    HMODULE m = nullptr;
    char b[128];
    if (p && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCWSTR)p, &m) && m) {
        wchar_t name[MAX_PATH] = {};
        GetModuleFileNameW(m, name, MAX_PATH);
        snprintf(b, sizeof(b), "%s+0x%llX", Narrow(fs::path(name).filename().wstring()).c_str(),
                 (unsigned long long)((uintptr_t)p - (uintptr_t)m));
    } else {
        snprintf(b, sizeof(b), "%p", p);
    }
    return b;
}

std::string EngineSizesText() {
    float rt[4][2] = {};
    int post[2] = {};
    if (!clones::EngineSizes(rt, post)) return "not readable";
    char b[160];
    snprintf(b, sizeof(b), "contexts %gx%g %gx%g %gx%g %gx%g, postprocess %dx%d", rt[0][0], rt[0][1], rt[1][0], rt[1][1],
             rt[2][0], rt[2][1], rt[3][0], rt[3][1], post[0], post[1]);
    return b;
}

void* OriginalOf(ID3D11View* v) {
    if (!v) return nullptr;
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    return clones::Original(r.Get());
}

// A short id of a resource for comparing map lines (low bits of its address), with "c" when it is a clone.
std::string ResId(void* r) {
    char b[24];
    snprintf(b, sizeof(b), "@%05llx%s", (unsigned long long)(((uintptr_t)r >> 4) & 0xfffff),
             clones::Original(r) != r ? "c" : "");
    return b;
}

void MapDetail(ID3D11DeviceContext* c) {
    constexpr UINT kSrvs = 32, kCbs = 14;
    ID3D11ShaderResourceView* srv[kSrvs] = {};
    c->PSGetShaderResources(0, kSrvs, srv);
    for (UINT i = 0; i < kSrvs; ++i) {
        if (!srv[i]) continue;
        ComPtr<ID3D11Resource> r;
        srv[i]->GetResource(&r);
        srv[i]->Release();
        const std::pair<UINT, void*> k{i, r.Get()};
        if (std::find(g_map.srvs.begin(), g_map.srvs.end(), k) != g_map.srvs.end()) continue;
        if (g_map.srvs.size() >= 96) {
            g_map.srvMore = true;
            continue;
        }
        g_map.srvs.push_back(k);
    }
    ID3D11Buffer* cb[kCbs] = {};
    c->PSGetConstantBuffers(0, kCbs, cb);
    for (UINT i = 0; i < kCbs; ++i) {
        if (!cb[i]) continue;
        const std::pair<UINT, void*> k{i, cb[i]};
        cb[i]->Release();
        if (std::find(g_map.cbs.begin(), g_map.cbs.end(), k) == g_map.cbs.end() && g_map.cbs.size() < 48)
            g_map.cbs.push_back(k);
    }
}

void MapNote(ID3D11View* v, const char* kind) {
    if (!v) return;
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    for (int i = 0; i < g_map.nseen; ++i)
        if (g_map.seen[i] == r.Get()) return;
    if (g_map.nseen == (int)std::size(g_map.seen)) {
        g_map.more = true;
        return;
    }
    g_map.seen[g_map.nseen++] = r.Get();
    bool ok = false;
    const D3D11_TEXTURE2D_DESC d = DescOf(r.Get(), &ok);
    char b[96];
    if (ok)
        snprintf(b, sizeof(b), "%s%s %ux%u f%d x%u%s%s", g_map.targets.empty() ? "" : ", ", kind, d.Width, d.Height,
                 (int)d.Format, d.SampleDesc.Count, d.ArraySize > 1 ? " array" : "",
                 g_map.detail ? (" " + ResId(r.Get())).c_str() : "");
    else
        snprintf(b, sizeof(b), "%s%s (not 2D)", g_map.targets.empty() ? "" : ", ", kind);
    g_map.targets += b;
}

// O3: a new segment of a mapped CForwardRender at each target bind.
void MapSegBind(UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    if (g_map.segs.size() >= 64) {
        g_map.segMore = true;
        return;
    }
    TaskMap::Seg s;
    s.first = g_map.draws;
    auto note = [&](ID3D11View* v, const char* kind, int k) {
        if (!v) return;
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        s.res[k] = clones::Original(r.Get());
        bool ok = false;
        const D3D11_TEXTURE2D_DESC d = DescOf(r.Get(), &ok);
        char b[96];
        if (ok)
            snprintf(b, sizeof(b), "%s%s%d %ux%u f%d x%u%s %s", s.targets.empty() ? "" : " ", kind, k == 8 ? 0 : k,
                     d.Width, d.Height, (int)d.Format, d.SampleDesc.Count, d.ArraySize > 1 ? " array" : "",
                     ResId(s.res[k]).c_str());
        else
            snprintf(b, sizeof(b), "%s%s%d (not 2D)", s.targets.empty() ? "" : " ", kind, k == 8 ? 0 : k);
        s.targets += b;
    };
    for (UINT i = 0; i < n && i < 8 && rtv; ++i) note(rtv[i], "rt", (int)i);
    note(dsv, "ds", 8);
    if (s.targets.empty()) s.targets = "none";
    g_map.segs.push_back(std::move(s));
}

// O3: a draw of a mapped CForwardRender: the PS kind, the VS patch, self-reads and the target-size PS textures.
void MapSegDraw(ID3D11DeviceContext* c) {
    if (g_map.segs.empty()) MapSegBind(0, nullptr, nullptr);
    TaskMap::Seg& s = g_map.segs.back();
    ++s.draws;
    const mvrps::Info info = mvrps::InfoOf(GetPs(c));
    ++s.ps[std::min(3, (int)info.kind)];
    ID3D11VertexShader* vs = nullptr;
    c->VSGetShader(&vs, nullptr, nullptr);
    if (vs) {
        if (!mvrvs::IsPatched(vs)) ++s.vsPlain;
        vs->Release();
    } else {
        ++s.vsPlain;
    }
    UINT tw = 0, th = 0;
    for (void* r : s.res) {
        bool ok = false;
        const D3D11_TEXTURE2D_DESC d = r ? DescOf((ID3D11Resource*)r, &ok) : D3D11_TEXTURE2D_DESC{};
        if (ok) {
            tw = d.Width;
            th = d.Height;
            break;
        }
    }
    constexpr UINT kSrvs = 32;
    ID3D11ShaderResourceView* srv[kSrvs] = {};
    c->PSGetShaderResources(0, kSrvs, srv);
    bool self = false, other = false;
    for (UINT i = 0; i < kSrvs; ++i) {
        if (!srv[i]) continue;
        ComPtr<ID3D11Resource> r;
        srv[i]->GetResource(&r);
        srv[i]->Release();
        void* o = clones::Original(r.Get());
        for (void* t : s.res)
            if (t && t == o) self = true;
        bool ok = false;
        const D3D11_TEXTURE2D_DESC d = DescOf(r.Get(), &ok);
        if (!ok || !tw) continue;
        const bool full = d.Width == tw && d.Height == th;
        const bool half = d.Width == (tw + 1) / 2 && d.Height == (th + 1) / 2;
        if (!full && !half) continue;
        bool patched = false;
        for (unsigned k = 0; k < mvrps::kTextures; ++k)
            if (info.slot[k] == i) patched = true;
        if (!patched) other = true;
        char b[80];
        snprintf(b, sizeof(b), "t%u %ux%u f%d %s%s", i, d.Width, d.Height, (int)d.Format, ResId(o).c_str(),
                 patched ? "" : "!");
        if (s.tex.find(b) != std::string::npos) continue;
        if (s.ntex >= 12) continue;
        ++s.ntex;
        s.tex += s.tex.empty() ? "" : ", ";
        s.tex += b;
    }
    if (self) ++s.selfReads;
    if (other) ++s.screenOther;
}

void MapBind(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    if (!g_map.on || t_internal || c != Imm()) return;
    ++g_map.binds;
    for (UINT i = 0; i < n && rtv; ++i) MapNote(rtv[i], "rt");
    MapNote(dsv, "ds");
    if (g_map.fwd) S1Protect("forward map bind", [&] { MapSegBind(n, rtv, dsv); });
}

// ---------------------------------------------------------------- D3D11 hooks

using VSSetShaderFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11VertexShader*, ID3D11ClassInstance* const*,
                                               UINT);
using VSSetCbFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*);
using VSSetCb1Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext1*, UINT, UINT, ID3D11Buffer* const*, const UINT*,
                                            const UINT*);
using DrawIndexedInstancedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using DrawInstancedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using DrawAutoFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
using DrawIndirectFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
VSSetShaderFn o_vsSet = nullptr;
VSSetCbFn o_vsCb = nullptr;
VSSetCb1Fn o_vsCb1 = nullptr;
VSSetCbFn o_psCb = nullptr;  // the same signatures for the PS
VSSetCb1Fn o_psCb1 = nullptr;
DrawIndexedInstancedFn o_dii = nullptr;
DrawInstancedFn o_di = nullptr;
DrawAutoFn o_da = nullptr;
DrawIndirectFn o_diii = nullptr, o_dii2 = nullptr;
using IaSetLayoutFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11InputLayout*);
IaSetLayoutFn o_iaLayout = nullptr;
ID3D11InputLayout* g_layout = nullptr;  // bound on the immediate context (by instancing; only compared and bound again)
bool g_d3dHooked = false;

bool InPass(ID3D11DeviceContext* c) { return t_pass && !t_internal && c == Imm(); }

// `d` on slice `slice` alone.
template <class Desc>
bool SliceDesc(Desc& d, UINT slice);
template <>
bool SliceDesc(D3D11_RENDER_TARGET_VIEW_DESC& d, UINT slice) {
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
template <>
bool SliceDesc(D3D11_DEPTH_STENCIL_VIEW_DESC& d, UINT slice) {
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

// ---------------------------------------------------------------- the four views (mvr_four_views, mvr_pass.h)

// Outer L's live track and G-buffer passes draw every view: instances 0..3 are outer L, outer R, focus L and focus R
// (four_views.h), each into its slice through its viewport. Slices 0 and 1 are outer's and focus L's as without them, so at
// any trouble the rest of the pass goes on the old way in the same copies (FourFallBack) and outer R records and draws its
// own passes in its group: no frame misses an object.
constexpr UINT kFourSlice[4] = {0, kRightBase, 1, kRightBase + 1};  // by view
constexpr int kFourTex = (int)fourviews::kTextures * 3;  // t21..t41
// After a stop the passes go the old way for kFourPause frames, twice as many after each further stop, at most kFourPauseMax;
// kFourGood good frames in a row begin with the short pause again. kFourSoftRun: soft stops in a row that count as a stop.
constexpr uint64_t kFourPause = 60, kFourPauseMax = 1920, kFourGood = 600, kFourWatchAgain = 72;
constexpr unsigned kFourSoftRun = 30, kFourBlocks = 64, kFourStopLogs = 3;

struct FourTarget {  // outer R's image, until its group takes it
    ID3D11Resource* orig = nullptr;
    ComPtr<ID3D11Texture2D> arr;
    D3D11_TEXTURE2D_DESC desc{};
    UINT slice = 0;
    bool depth = false, last = false;  // last: written by the live track pass's last draw
};
struct TailCopy {  // a target of the tail: slice 0 outer L, slice 1 outer R
    ID3D11Resource* orig = nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> arr;
    ComPtr<ID3D11RenderTargetView> both, right;
    bool used = false, bound = false;
};
struct FourBlock {  // something in outer L's passes the four views cannot take, with how often it came
    std::string why, vs, ps;  // the shaders' checksums; empty: not at a draw
    const char* pass = "";
    int slot = -1, fmt = 0;   // the PS slot of the texture (-1: a target or none)
    UINT w = 0, h = 0;        // of the texture or the target
    bool soft = false;        // goes away by itself
    uint64_t n = 0, frames = 0, first = 0, last = 0, shown = 0;
    unsigned drawLo = 0, drawHi = 0, stops = 0;
};
struct FourLook {  // a watched frame of outer L's two passes
    bool lt = false, fwd = false, tail = false, late = false, other = false, done = false;  // late: the G-buffer bound after the masks
    bool began = false, fraction = false;  // forward: its first target of outer's size came; one of another size is bound
    std::string otherWhy;
    UINT w = 0, h = 0;
    unsigned blocks = 0, pending = 0, draws = 0;
    std::vector<ID3D11Resource*> map, g, mask, half, bound;  // the targets so far, those bound now; only compared
    std::vector<ID3D11Resource*> mapRead;  // of `map`, read by the G-buffer pass
    struct Cam {
        ID3D11Buffer* b;
        UINT first, num;
    };
    std::vector<Cam> cams;
};
struct FourStats {
    uint64_t frames = 0, ran = 0, would = 0, draws = 0, tailDraws = 0, sunDraws = 0, ltDraws = 0, falls = 0;
    double passMs = 0, ltMs = 0, giveMs = 0, oldMs = 0;
    uint64_t oldPasses = 0;
    std::vector<Reason> reasons;
    uint64_t lit = 0, litGiven = 0;  // outer R's early SSAO and lights, those given back to its group
    uint64_t fwd = 0, fwdDraws = 0;  // frames whose forward pass drew every view, its draws
    double litMs = 0, fwdMs = 0;
    uint64_t fwdWould = 0;  // observe: frames whose forward pass too could have drawn every view
    std::vector<Reason> fwdReasons;
    // Draws of outer L's SSAO and lights, those with a G-buffer depth bound they may write, those that do.
    uint64_t litSeen = 0, litDraws = 0, litDepth = 0, litWrites = 0;
    uint64_t pairDraws = 0, pairNot = 0;  // draws by MVR (mvr_four_mvr), draws of such a pass by four instances
    uint64_t effects[2][2][3] = {};  // draws of rays, flare and screen dirt: by outer eye, inside CPhase3Render or not
};
// When outer L's passes may draw every view: the live track and the G-buffer pass (GateG), the forward pass (GateF), which
// needs the first in the same frame and stops alone.
enum { GateG, GateF };
struct FourGate {
    // The passes are watched (drawn the old way) until every shader and target they use is ready.
    bool ready = false, watch = false;
    uint64_t watchNext = 0;
    unsigned watchArrays = 0, arrayTries = 0;
    std::string watchBad;
    uint64_t hold = 0;  // the pause ends at this frame
    unsigned stops = 0, streak = 0, softRun = 0;
    uint64_t good = 0;  // frames since the latest stop
    bool modesOk = false;  // observe: the settings and the frame's data allow it
    uint64_t okFrame = 0;  // observe: the latest frame without an obstacle
    std::string why;       // of this frame
    uint64_t whyFrame = 0;
};
// A target both outers draw into, whose copy of outer R's own the forward pass of four views needs (clones::WantRight): as
// bound by the game, before any mapping (only compared).
enum { SharedG = 1, SharedLit = 2, SharedFwd = 4, SharedMap = 8 };
struct FourShared {
    ID3D11Resource* res = nullptr;
    unsigned in = 0;  // the tasks that draw into it
};
struct FourState {
    bool on = false;
    bool observe = false;  // mvr_four_views 2 and 4: every frame is watched, none is drawn with four views
    bool forward = false;  // mvr_four_views 3 and 4: the forward pass too
    FourGate g[2];
    bool watching = false, watchedLt = false;  // a watched task runs now
    uint8_t* watchTask = nullptr;
    uint8_t* checkTask = nullptr;  // outer R's CForwardRender with a camera check due
    uint64_t want = 0, lt = 0, gbuf = 0, ltSkip = 0, buildSkip = 0;  // frames
    // Outer R's SSAO and lights ran in outer L's group, on its own copies; its images went back into the shared targets.
    uint64_t lit = 0, litGiven = 0, fwd = 0;
    std::vector<FourShared> shared;
    unsigned note = 0;             // the binds of the task running now are noted for `shared`
    uint8_t* noteTask = nullptr;
    uint8_t* fwdTask = nullptr;    // an outer eye's CPhase3Render running now
    bool litAsk = false, litDsv = false;  // the lights' depth view is to be asked for; it is the G-buffer's and writable
    uint64_t litBad = 0;           // the latest frame whose SSAO or lights wrote the G-buffer's depth
    bool sharedLogged = false;
    unsigned draw = 0;             // of the pass
    bool fault = false;            // an exception: off until the setting goes on again
    std::vector<FourBlock> blocks;
    uint64_t blocksLost = 0;       // past kFourBlocks
    FourLook look;
    bool kept = false;
    std::vector<FourTarget> maps, targets, masks, halves;  // halves: the forward pass's targets of another size
    std::vector<OtherClear> halfClears;  // of such targets, without a draw
    std::vector<FourTarget> own;         // outer R's own copies of the forward pass's targets, with the pass's
    ID3D11Resource* ownPair[2] = {};     // its color and depth of them
    std::vector<TailCopy> tail;
    FourStats st, tot;
};
FourState g_four;
constexpr uint64_t kPairPause = 600;
struct FourPairs {  // mvr_four_mvr
    bool on = true;
    bool ready = false;    // this frame's passes go by MVR
    bool failed = false;   // the driver refused to switch the views: off until the setting goes on again
    unsigned pending = 0;  // draws of this frame whose shaders are being made
    uint64_t hold = 0;     // four instances until this frame
    std::vector<Reason> reasons;  // of draws by four instances
};
FourPairs g_pairs;
bool g_testPairFault = false;
// Why the four views cannot go by MVR at all (null: they can).
const char* PairsWhy() {
    return !g_pairs.on                       ? "mvr_four_mvr off"
           : g_g.api != mvrvs::Api::Nvapi    ? "no NVIDIA Multi-View Rendering"
           : g_pairs.failed                  ? "the driver refused to switch the views"
                                             : nullptr;
}
bool g_fourSoft = false;  // the reason just returned goes away by itself
bool g_fourPlain = false;  // the draw going out is the game's own (its other view is drawn already)

// The state of the draws with several views.
struct FourDraws {
    ID3D11VertexShader *gameVs = nullptr, *vsBound = nullptr;
    const fourviews::Shader *vs = nullptr, *ps = nullptr;
    const fourviews::Shader *vsPair = nullptr, *psPair = nullptr;  // for MVR (Pass::fourPairs, fourAsk)
    bool pair = false;  // this draw goes by MVR
    // The corner layout: a draw by MVR has the slices' viewport (vpSlice) in the place of outer's (vpOuter); vpOwn: it is bound.
    D3D11_VIEWPORT vpOuter{}, vpSlice{};
    bool vpOwn = false;
    ID3D11PixelShader *gamePs = nullptr, *psBound = nullptr;
    uint32_t psSets = 0;
    bool psKnown = false;
    bool psPairKnown = false;
    mvrps::Info psInfo{};
    struct Window {
        ID3D11Buffer* b = nullptr;
        UINT first = 0, num = 0;
        bool fresh = true;  // no rows made for it yet
    } win[2];  // VS and PS constant buffer 12
    fourviews::Rows base, bases[2];  // of the bound targets' size; by set of rows (1: targets of another size)
    int set = 0;
    UINT other[4] = {};  // the sizes set 1 is for: outer's target, focus's clone
    ID3D11ShaderResourceView *texIn[fourviews::kTextures] = {}, *texOut[3][fourviews::kTextures] = {};  // the forward pass's latest views
    ID3D11Buffer *camVs = nullptr, *camPs = nullptr, *vsCb = nullptr, *psCb = nullptr;
    ID3D11ShaderResourceView* tex[kFourTex] = {};
    uint32_t texGen = 0;
    bool texOk = false, texBound = false, overlay = false;  // overlay: a copy of the pass is bound as a texture
    ID3D11ShaderResourceView *mapGame = nullptr, *map[3] = {};
    ID3D11InputLayout *layout = nullptr, *twin = nullptr;  // of this draw: the game's, the one with steps for four views
    ID3D11InputLayout *layoutKey = nullptr, *layoutTwin = nullptr;
    unsigned layoutViews = 0;
    uint32_t layoutGen = 0;
    bool layoutFailed = false, layoutCached = false;
};
FourDraws g_fd;

WantFourFn g_wantFourFn = nullptr;  // the smoke's stand-in for clones::WantFourSlices
void WantFour(ID3D11Resource* r, bool ownClones) {
    if (g_wantFourFn)
        g_wantFourFn(r, ownClones);
    else if (!g_cloneFn)
        clones::WantFourSlices(r, ownClones);
}
UINT FourSlice(unsigned view) { return g_p.fourOuters || g_p.part == PartTail ? view : kFourSlice[view]; }

void FourWhyNot(int gate, const std::string& why) {
    FourGate& g = g_four.g[gate];
    if (g.whyFrame == g_frame && !g.why.empty()) return;  // the first one counts
    g.why = why;
    g.whyFrame = g_frame;
}
// The gate of the pass running now.
int PassGate() { return g_p.part != PartNone && g_p.forward && !g_p.lt ? GateF : GateG; }

// The smoke's stand-ins for clones::WantRight, RightOf and SetRight.
RightFns g_rightFns;
bool WantRight(ID3D11Resource* r) { return g_rightFns.want ? g_rightFns.want(r) : clones::WantRight(r); }
ID3D11Texture2D* RightOf(ID3D11Resource* r, UINT* slice = nullptr) { return g_rightFns.of ? g_rightFns.of(r, slice) : clones::RightOf(r, slice); }
void SetRight(bool on) {
    if (g_rightFns.set)
        g_rightFns.set(on);
    else
        clones::SetRight(Imm(), on);
}

// Where the passes are now, for the obstacles: set at each draw and bind.
struct FourAt {
    unsigned draw = 0;
    std::string vs, ps;
    int slot = -1, fmt = 0;
    UINT w = 0, h = 0;
    void Texture(ID3D11View* v, int at) {
        ComPtr<ID3D11Resource> r;
        if (v) v->GetResource(&r);
        const D3D11_TEXTURE2D_DESC d = DescOf(r.Get());
        slot = at;
        w = d.Width;
        h = d.Height;
        fmt = (int)d.Format;
    }
};
FourAt g_fourAt;

std::string FourBlockText(const FourBlock& b) {
    char d[320];
    std::string s = std::string("outer L's ") + b.pass + " pass: " + b.why + " (";
    if (b.drawHi) {
        snprintf(d, sizeof(d), b.drawLo == b.drawHi ? "draw %u" : "draws %u to %u", b.drawLo, b.drawHi);
        s += d;
    } else {
        s += "no draw";
    }
    if (!b.vs.empty()) s += ", VS " + b.vs;
    if (!b.ps.empty()) s += ", PS " + b.ps;
    if (b.w) {
        if (b.slot >= 0)
            snprintf(d, sizeof(d), ", PS t%d %u x %u fmt %d", b.slot, b.w, b.h, b.fmt);
        else
            snprintf(d, sizeof(d), ", target %u x %u fmt %d", b.w, b.h, b.fmt);
        s += d;
    }
    return s + ")";
}

// Counts an obstacle (`at` null: not at a draw or a bind); the first of its kind goes to the log. Null: the list is full.
FourBlock* FourNote(const char* pass, const std::string& why, const FourAt* at, bool soft, bool log) {
    FourState& f = g_four;
    const FourAt none;
    const FourAt& a = at ? *at : none;
    FourBlock* b = nullptr;
    for (FourBlock& e : f.blocks)
        if (!strcmp(e.pass, pass) && e.why == why && e.vs == a.vs && e.ps == a.ps && e.slot == a.slot && e.w == a.w && e.h == a.h) b = &e;
    if (!b) {
        if (f.blocks.size() >= kFourBlocks) return ++f.blocksLost, nullptr;
        b = &f.blocks.emplace_back();
        b->why = why;
        b->vs = a.vs;
        b->ps = a.ps;
        b->pass = pass;
        b->slot = a.slot;
        b->fmt = a.fmt;
        b->w = a.w;
        b->h = a.h;
        b->first = g_frame;
        b->drawLo = b->drawHi = a.draw;
    }
    b->soft = soft;
    ++b->n;
    b->frames += b->last != g_frame || b->n == 1;
    b->last = g_frame;
    b->drawLo = std::min(b->drawLo, a.draw);
    b->drawHi = std::max(b->drawHi, a.draw);
    if (log && b->n == 1 && !soft) Log("MVR four views: obstacle in frame %llu: %s", (unsigned long long)g_frame, FourBlockText(*b).c_str());
    return b;
}
const char* FourPassName() { return PassGate() == GateF ? "forward" : g_p.lt ? "live track" : g_p.part == PartTail ? "G-buffer (masks)" : "G-buffer"; }

// The four views end in this pass: the reason, and for one that does not go away by itself a pause. here: at the draw or the
// bind of g_fourAt.
void FourStop(const char* why, bool here) {
    FourState& f = g_four;
    const int gate = PassGate();
    FourGate& g = f.g[gate];
    const std::string text = why ? why : "?";
    bool soft = g_fourSoft;
    g_fourSoft = false;
    g.softRun = soft ? g.softRun + 1 : 0;
    if (g.softRun >= kFourSoftRun) {
        g.softRun = 0;
        soft = false;
    }
    FourWhyNot(gate, text);
    ++f.st.falls;
    ++f.tot.falls;
    g.ready = false;
    g.watchNext = g_frame + 1;
    if (g.good >= kFourGood) g.streak = 0;
    g.good = 0;
    FourBlock* b = FourNote(FourPassName(), text, here ? &g_fourAt : nullptr, soft, false);
    if (b) ++b->stops;
    if (soft) return;
    const uint64_t pause = std::min(kFourPause << std::min(g.streak, 10u), kFourPauseMax);
    ++g.streak;
    ++g.stops;
    g.hold = g_frame + pause;
    if (b && b->stops <= kFourStopLogs)
        Log("MVR four views: WARNING: stopped in frame %llu at %s; outer R draws its own %s in this frame and the next %llu",
            (unsigned long long)g_frame, FourBlockText(*b).c_str(), gate == GateF ? "forward pass" : "G-buffer", (unsigned long long)pause);
}

// Whether this device and context can do it, asked once per device.
const char* FourSupport(ID3D11DeviceContext* c) {
    static ID3D11Device* asked = nullptr;
    static const char* why = nullptr;
    if (asked == g_g.dev.Get()) return why;
    asked = g_g.dev.Get();
    D3D11_FEATURE_DATA_D3D11_OPTIONS3 o{};
    why = !g_g.c1 ? "no ID3D11DeviceContext1"
          : FAILED(g_g.dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS3, &o, sizeof(o))) ||
                  !o.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer
              ? "the graphics card takes no array slice from a vertex shader"
          : !g_drawHooks || !g_cbTracked ? "a D3D11 hook is missing"
          : !sunfx::TracksPs(c)          ? "the pixel shader hook does not see the game's context"
                                         : nullptr;
    return why;
}

// What in the settings and the frame's data keeps outer L's passes from drawing every view; null: nothing.
const char* FourModesWhy() {
    FourState& f = g_four;
    const Win &l = g_win[0], &r = g_win[1];
    const char* why =
        !g_enabled                                     ? "MVR G-buffer off (hotkey)"
        : g_mode != Mode::Skip || g_early != 1         ? "a diagnosis mode of the G-buffer or of the early SSAO and lights is on"
        : !g_forwardOn || g_liveFaultOff               ? "the live forward pass is off (mvr_forward)"
        : !g_gbufPsOn || !mvrps::On()                  ? "the PS patch is off (mvr_gbuffer_ps)"
        : !g_ltEarlyOn || (!SrScene() && g_ltMvr != 1) ? "focus's live track map does not come from outer's pass"
        : OuterRSkipOn()                               ? "mvr_outer_r_skip is on"
        : g_shot.armed || g_fshot.armed                ? "shot frame"
        : g_ltMapFrame                                 ? "task map frame"
        : eyeconsts::Probing()                         ? "the eye constants probe runs"
        : f.fault                                      ? "off after an exception until the setting goes on again"
        : f.g[GateG].hold > g_frame                    ? "a pause after a stop"
        : !l.valid || l.frame != g_frame || !r.valid || r.frame != g_frame ? "no focus window of both eyes"
                                                                           : fourviews::FaultWhy();
    if (!why) why = fourviews::EyesWhy();
    if (!why) why = fourviews::CameraWhy();
    if (!why && !EnsureGpu(Imm())) why = "no D3D11 objects";
    if (!why) why = FourSupport(Imm());
    return why;
}
// Why outer L's passes of this frame do not draw every view (null: they do; "": the setting is off).
const char* FourWhy() {
    FourState& f = g_four;
    if (!f.on) return "";
    const char* why = FourModesWhy();
    const FourGate& g = f.g[GateG];
    if (!why && !g.ready) why = g.watchBad.empty() ? "the passes are watched first" : g.watchBad.c_str();
    return why;
}

// ---- the forward pass: outer R's own copies, its SSAO and lights in outer L's group

constexpr const char kFourNoOwn[] = "a target both outers draw into cannot have a copy of outer R's own";
// From the binds and clears of a noted task, with the game's views.
void FourNoteTarget(ID3D11View* v) {
    FourState& f = g_four;
    if (!v) return;
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    if (f.note != SharedLit) {  // not the masks, not the forward pass's targets of another size (their image is given back)
        const D3D11_TEXTURE2D_DESC d = SeenDescOf(r.Get());
        const Sizes cur = Cur();
        if (d.Width != (OuterCloned() ? cur.ow : g_win[0].w) || d.Height != (OuterCloned() ? cur.oh : g_win[0].h)) return;
    }
    for (FourShared& s : f.shared)
        if (s.res == r.Get()) {
            s.in |= f.note;
            return;
        }
    if (f.shared.size() < 32) f.shared.push_back({r.Get(), f.note});
}
// SSAO and the lights must not write the G-buffer's depth: the forward pass of four views starts from the depth the G-buffer
// pass left in every view's slice. Every draw with a writable view of it is looked at.
constexpr const char kFourLitDepth[] = "SSAO or the lights write the G-buffer's depth or stencil";
bool FourLitWatched() { return g_four.note == SharedLit; }
bool FourGbufDsv(ID3D11DepthStencilView* v) {
    if (!v) return false;
    void* res = OriginalOf(v);
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    return std::any_of(g_four.shared.begin(), g_four.shared.end(),
                       [&](const FourShared& s) { return (s.in & SharedG) && (s.res == r.Get() || (void*)s.res == res); });
}
void FourLitBad() {
    FourState& f = g_four;
    FourNote("SSAO and lights", kFourLitDepth, &g_fourAt, false, true);
    f.litBad = g_frame;
    f.g[GateF].ready = false;
    if (f.g[GateF].watchBad.empty()) f.g[GateF].watchBad = kFourLitDepth;
    if (f.observe) FourWhyNot(GateF, kFourLitDepth);
}
void FourLitDraw(ID3D11DeviceContext* c) {
    FourState& f = g_four;
    if (f.litAsk) {
        f.litAsk = false;
        ComPtr<ID3D11DepthStencilView> ds;
        c->OMGetRenderTargets(0, nullptr, &ds);
        f.litDsv = FourGbufDsv(ds.Get()) && !DsvReadOnly(ds.Get());
    }
    const bool writes = f.litDsv && DsWrites(c);
    for (FourStats* st : {&f.st, &f.tot}) {
        ++st->litDraws;
        st->litDepth += f.litDsv;
        st->litWrites += writes;
    }
    if (!writes) return;
    g_fourAt = FourAt{};
    ComPtr<ID3D11DepthStencilView> ds;
    c->OMGetRenderTargets(0, nullptr, &ds);
    g_fourAt.Texture(ds.Get(), -1);
    FourLitBad();
}
void FourLitClear(ID3D11DepthStencilView* v) {
    if (!FourGbufDsv(v)) return;
    for (FourStats* st : {&g_four.st, &g_four.tot}) ++st->litWrites;
    g_fourAt = FourAt{};
    g_fourAt.Texture(v, -1);
    FourLitBad();
}
// Rays, flare and screen dirt go over the picture after the forward pass; one drawn inside it stops the four views.
void FourCountEffect() {
    int group = -1;
    const sunfx::Kind k = sunfx::ScreenEffect(group);
    if (k == sunfx::KindNone || group < kOuterL || group > kOuterR) return;
    const int at = k == sunfx::KindRays ? 0 : k == sunfx::KindFlare ? 1 : 2;
    for (FourStats* st : {&g_four.st, &g_four.tot}) ++st->effects[group][g_four.fwdTask != nullptr][at];
}
bool FourEffect() {
    int group = -1;
    return sunfx::ScreenEffect(group) != sunfx::KindNone;
}
constexpr const char kFourEffect[] = "a sun effect or the screen dirt inside the forward pass";
// Null: every target both outers draw into has outer R's own copy (asked for where not).
const char* FourSharedWhy() {
    FourState& f = g_four;
    bool ready = true;
    unsigned in = 0;
    for (const FourShared& s : f.shared) {
        in |= s.in;
        if (RightOf(s.res)) continue;
        if (!WantRight(s.res)) return kFourNoOwn;
        ready = false;
    }
    return (in & (SharedG | SharedLit)) != (SharedG | SharedLit) ? "the targets of SSAO and the lights are not known yet"
           : !ready                                              ? "outer R's own copies are being made"
                                                                 : nullptr;
}
// Why outer L's forward pass of this frame does not draw every view (null: it does; "": the setting is off). Asked right
// before outer L's CPhase3Render.
const char* FourFwdWhy() {
    FourState& f = g_four;
    const FourGate& g = f.g[GateF];
    if (!f.on || !f.forward || f.observe) return "";
    if (f.gbuf != g_frame) return "outer R's G-buffer did not come from outer L";
    if (g.hold > g_frame) return "a pause after a stop";
    if (f.litBad == g_frame) return kFourLitDepth;
    if (!g_ssaoVt || !g_phase2Vt || !g_phase3Vt || !g_phase3BuildVt) return "a task of the forward pass was not found";
    if (const char* why = LiveWanted(0)) return *why ? why : "the live forward pass is off (mvr_forward)";
    if (!TwinsReady()) return "focus R's own clones are not made yet";
    if (const char* why = FourSharedWhy()) return why;
    if (!g.ready) return g.watchBad.empty() ? "the pass is watched first" : g.watchBad.c_str();
    return nullptr;
}


// ---- copies

// A copy of a target for the four views' own passes: the game's array itself when it has four slices.
int FourCopyFor(ID3D11DeviceContext* c, ID3D11Resource* res, const D3D11_TEXTURE2D_DESC& d, bool isArray) {
    Pass& p = g_p;
    const bool ms = d.SampleDesc.Count != 1;  // the forward pass's: only as the game's own array, focus's clones in it
    const bool cornerOther = p.corner && !isArray && p.otherAw && d.Width == p.otherTw && d.Height == p.otherTh;
    const bool corner = (p.corner && !isArray && d.Width == p.w && d.Height == p.h) || cornerOther;
    const bool native = isArray && g_nativeOn && !p.fourOuters && d.ArraySize == 4 && IsScratch(res) == !(p.lt || ms);
    if (ms && !native) return -1;
    const UINT slices = p.fourOuters ? 2 : 4, aw = cornerOther ? p.otherAw : corner ? p.sw : d.Width,
               ah = cornerOther ? p.otherAh : corner ? p.sh : d.Height;
    // Outer R's CForwardRender: its own copy of a target, whose image is still in the copy outer L's forward pass drew into.
    ID3D11Texture2D* drawn = nullptr;
    for (const FourTarget& t : g_four.own)
        if (p.base && !native && t.orig == res) drawn = t.arr.Get();
    if (p.base && !native && !drawn) return -1;
    int slot = -1;
    for (int k = 0; k < (int)g_copies.size(); ++k) {
        Copy& cp = g_copies[k];
        if (cp.orig != res || !cp.family || cp.base != p.base) continue;
        if (SameLayout(cp.desc, d) && cp.native == native && cp.aw == aw && cp.ah == ah && cp.slices == slices && (!drawn || cp.arr.Get() == drawn)) {
            cp.used = true;
            cp.lastFrame = g_frame;
            return k;
        }
        slot = k;
        break;
    }
    if (slot < 0) slot = FreeCopy();
    if (slot < 0 && (int)g_copies.size() >= kMaxCopies) return -1;
    Copy cp;
    cp.orig = res;
    cp.desc = d;
    const D3D11_TEXTURE2D_DESC seen = isArray ? SeenDescOf(res) : d;
    cp.tw = seen.Width;
    cp.th = seen.Height;
    cp.lastSeen = g_frame;
    cp.depth = (d.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
    cp.native = native;
    cp.slices = slices;
    cp.aw = aw;
    cp.ah = ah;
    cp.family = true;
    cp.base = p.base;
    return MakeCopy(c, std::move(cp), res, drawn, corner, slot);
}

// The game's view `like` of a texture, on slice `slice` of `arr`.
ID3D11ShaderResourceView* SliceSrv(ID3D11Texture2D* arr, UINT slice, ID3D11ShaderResourceView* like) {
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    like->GetDesc(&d);
    if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) {
        const D3D11_TEX2D_SRV t = d.Texture2D;
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray = {t.MostDetailedMip, t.MipLevels, slice, 1};
    } else if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY) {
        d.Texture2DArray.FirstArraySlice = slice;
        d.Texture2DArray.ArraySize = 1;
    } else {
        return nullptr;
    }
    return static_cast<ID3D11ShaderResourceView*>(CloneViewOf(arr, 2, &d, sizeof(d)));
}

// Outer R's image of the texture behind the game's view, in this frame: a target of the G-buffer pass, a mask of the tail
// or a live track map. Null: none.
ID3D11ShaderResourceView* RightSrv(ID3D11ShaderResourceView* like) {
    ComPtr<ID3D11Resource> r;
    like->GetResource(&r);
    for (const TailCopy& t : g_four.tail)
        if (t.used && t.orig == r.Get()) return SliceSrv(t.arr.Get(), 1, like);
    for (const auto* v : {&g_four.targets, &g_four.maps})
        for (const FourTarget& t : *v)
            if (t.orig == r.Get()) return SliceSrv(t.arr.Get(), t.slice, like);
    return nullptr;
}

bool FourLtLast(ID3D11DeviceContext* c, const DrawCall* call);  // below
const char* OtherWhy(UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv, UINT& tw, UINT& th, UINT& cw, UINT& ch);

// ---- entering and leaving

// From the VSSetShader hook, before the real call: the shader to bind in place of the game's.
ID3D11VertexShader* FourVs(ID3D11VertexShader* vs) {
    FourDraws& d = g_fd;
    d.gameVs = vs;
    d.vs = vs ? &fourviews::Vs(vs, g_g.dev.Get()) : nullptr;
    d.vsPair = vs && (g_p.fourPairs || g_p.fourAsk) ? &fourviews::PairVs(vs, g_p.corner, g_g.dev.Get()) : nullptr;
    const fourviews::Shader* use = g_p.fourPairs && d.vsPair && d.vsPair->state == fourviews::State::Ready ? d.vsPair : d.vs;
    d.vsBound = use && use->state == fourviews::State::Ready ? static_cast<ID3D11VertexShader*>(use->patched) : vs;
    return d.vsBound;
}

// The module's rows in VS slot 3 that would move a full-screen triangle of its own (null: none there that do).
ID3D11Buffer* Slot3Rows() { return t_pass && g_p.four ? g_fd.vsCb : CornerKeyBound() ? g_g.rowsCb.Get() : nullptr; }

// From the constant buffer hooks: a bind that reaches slot 12.
void FourCb(int stage, UINT start, UINT num, ID3D11Buffer* const* b, const UINT* first, const UINT* cnt) {
    constexpr UINT kSlot = fourviews::kCameraSlot;
    if (start > kSlot || start + num <= kSlot) return;
    const UINT i = kSlot - start;
    FourDraws::Window& w = g_fd.win[stage];
    ID3D11Buffer* nb = b ? b[i] : nullptr;
    const UINT f = first ? first[i] : 0, n = cnt ? cnt[i] : 0;
    if (w.b == nb && w.first == f && w.num == n) return;
    w = {nb, f, n, true};
}

// The draws of the MVR part from now on have `views` views: null, or why not (nothing is changed then). w x h: the size of
// the targets.
// The rows for targets of w x h; the pass's size for another size (Pass::otherJit) is set before.
bool FourRows(unsigned views, UINT w, UINT h, fourviews::StaticRows& rows) {
    Pass& p = g_p;
    float jit[2] = {};
    if (!FrameJitter(jit)) jit[0] = jit[1] = 0;
    if (!fourviews::ObjectRows(jit[0] / w, jit[1] / h, rows.vs)) return false;
    const uint32_t key[4] = {dxbc::kMvrVsMagic, FourSlice(1), FourSlice(2), FourSlice(3)}, psKey = dxbc::kMvrPsMagic;
    memcpy(rows.vs[12], key, sizeof(key));
    memcpy(&rows.ps[dxbc::kMvrPsEyesKeyRow][0], &psKey, sizeof(psKey));
    const float right[4][4] = {{1, 1, 0, 0}, {1, 1, 1, 1}, {(float)w, (float)h, (float)w, (float)h}, {1, 1, 1.0f / w, 1.0f / h}};
    memcpy(rows.ps[dxbc::MvrPsEyesViewRow(1)], right, sizeof(right));
    for (int e = 1; e >= 0 && views == 4; --e) {  // the left eye's last: the pass's own
        BuildRows(p, g_win[e]);
        const float* k = p.window;
        const float m[4][4] = {{k[0], 0, 0, k[1]}, {0, k[2], 0, k[3]}, {0, 0, 1, 0}, {0, 0, 0, 1}};
        memcpy(rows.vs[4 + 4 * e], m, sizeof(m));
        memcpy(rows.vs[fourviews::kVsPairRow + 8 * e], p.rows, sizeof(m) * 2);
        memcpy(rows.vs[fourviews::kVsPairRow + 16], p.rows + mvrvs::kCbView0Row, sizeof(m) * 2);  // zeros but in the corner layout
        float r[dxbc::kMvrPsRows][4];
        PsRows(p, r);
        float(*to)[4] = rows.ps + dxbc::MvrPsEyesViewRow(2 + e);
        memcpy(to[0], r[0], sizeof(r[0]) * 2);
        memcpy(to[2], r[dxbc::kMvrPsConstRow], sizeof(r[0]) * 2);
    }
    return true;
}
const char* FourEnter(ID3D11DeviceContext* c, unsigned views, UINT w, UINT h) {
    Pass& p = g_p;
    FourDraws& d = g_fd;
    d = FourDraws{};
    fourviews::StaticRows rows;
    if (!FourRows(views, w, h, rows)) return "no object matrices of the right eye";
    ID3D11DeviceContext1* c1 = g_g.c1.Get();
    Internal in;
    if (!fourviews::BeginRows(c1, rows, d.bases[0])) return "no D3D11 objects of the four views";
    d.base = d.bases[0];
    ResetLastTex();
    if (p.views != 1) SetViews(c, 1);
    p.views = 1;
    const bool byMvr = views == 4 && !PairsWhy();
    p.fourPairs = byMvr && g_pairs.ready;
    p.fourAsk = byMvr && !g_pairs.ready;
    ID3D11Buffer* b[2] = {};
    c1->VSGetConstantBuffers1(fourviews::kCameraSlot, 1, &b[0], &d.win[0].first, &d.win[0].num);
    c1->PSGetConstantBuffers1(fourviews::kCameraSlot, 1, &b[1], &d.win[1].first, &d.win[1].num);
    for (int i = 0; i < 2; ++i) {
        d.win[i].b = b[i];
        if (b[i]) b[i]->Release();  // only used while the context has it bound
    }
    ID3D11VertexShader* vs = nullptr;
    c->VSGetShader(&vs, nullptr, nullptr);
    if (vs) vs->Release();
    if (ID3D11VertexShader* use = FourVs(vs); use != vs) o_vsSet(c, use, nullptr, 0);
    sunfx::CurrentPs(c);  // while it is still the game's: known from here on without reading back
    if (o_iaLayout) NoteLayout(c);
    d.vsCb = d.base.vs;
    o_vsCb(c, mvrvs::kCbSlot, 1, &d.vsCb);
    p.four = views;
    p.vpCheck = true;
    return nullptr;
}

// The forward pass binds targets of another size (tw x th, focus's clones cw x ch) or its own again (tw 0): the rows, the
// jitter in them and the viewports follow.
const char* FourSize(ID3D11DeviceContext* c, UINT tw, UINT th, UINT cw, UINT ch) {
    Pass& p = g_p;
    FourDraws& d = g_fd;
    p.other = tw != 0;
    p.otherA = tw && !p.corner ? (double)cw / tw : 0;
    p.otherB = tw && !p.corner ? (double)ch / th : 0;
    const UINT size[4] = {tw, th, cw, ch};
    memcpy(p.otherJit, size, sizeof(size));
    p.vpCheck = true;
    const int set = tw ? 1 : 0;
    const bool made = !tw || (d.bases[1].vs && !memcmp(size, d.other, sizeof(size)));
    if (set == d.set && made) return nullptr;
    if (!made) {
        fourviews::StaticRows rows;
        if (!FourRows(4, tw, th, rows)) return "no object matrices of the right eye";
        Internal in;
        if (!fourviews::SecondRows(g_g.c1.Get(), rows, d.bases[1])) return "no D3D11 objects of the four views";
        memcpy(d.other, size, sizeof(size));
    }
    d.set = set;
    d.base = d.bases[set];
    d.win[0].fresh = d.win[1].fresh = true;
    d.camVs = d.camPs = d.psCb = nullptr;
    Internal in;
    d.vsCb = d.base.vs;
    o_vsCb(c, mvrvs::kCbSlot, 1, &d.vsCb);
    return nullptr;
}

// The game's shaders, viewport and constants back; the pass's other state stays.
void FourLeave(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    FourDraws& d = g_fd;
    if (!p.four) return;
    ID3D11PixelShader* const gamePs = sunfx::CurrentPs(c);
    OneViewNow(c);
    p.four = 0;
    Internal in;
    clones::RawScope raw;
    o_vsSet(c, d.gameVs, nullptr, 0);
    sunfx::SetPsRaw(c, gamePs);
    if (d.texBound) {
        ID3D11ShaderResourceView* none[kFourTex] = {};
        c->PSSetShaderResources(mvrps::kTexBase, kFourTex, none);
    }
    c->PSSetConstantBuffers(mvrps::kCbSlot, 1, &p.psSlot3);
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT n = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    c->RSGetViewports(&n, vp);
    if (d.vpOwn) vp[0] = d.vpOuter;
    if (n > 1) c->RSSetViewports(1, vp);
    d = FourDraws{};
    ResetLastTex();
}

// ---- draws

const char* FourStateWhy(ID3D11DeviceContext* c);  // below
// The views' viewports, once after each change that may move them. Null, or why the draw cannot go out.
const char* FourViewports(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    p.vpCheck = false;
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT n = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    c->RSGetViewports(&n, vp);
    if (!n) return "no viewport";
    FourDraws& d = g_fd;
    const D3D11_VIEWPORT bound = vp[0];
    d.vpOwn = d.vpOwn && n == p.four && !memcmp(&bound, &d.vpSlice, sizeof(bound));  // else the game's, which comes alone
    if (d.vpOwn) vp[0] = d.vpOuter;
    D3D11_VIEWPORT v[4] = {vp[0], vp[0], vp[0], vp[0]};
    if (p.four == 4) {
        const unsigned odd = p.oddViewports;
        ViewPair(c, "four views", n, vp, v[0], v[2]);
        v[1] = v[0];
        v[3] = v[2];
        if (p.oddViewports != odd) {
            p.oddViewports = odd;
            return "a viewport of another size in the corner layout";
        }
        if (p.corner && d.pair) {
            if (p.other) {
                v[0].Width = (float)p.otherAw;
                v[0].Height = (float)p.otherAh;
            } else if (!MapScaled(v[0], p.w, p.h, p.sw, p.sh, nullptr)) {
                return "a viewport of another size in the corner layout";
            }
        }
    }
    if (const char* why = FourStateWhy(c)) return why;
    d.vpOwn = p.four == 4 && p.corner && d.pair;
    if (d.vpOwn) {
        d.vpOuter = v[1];
        d.vpSlice = v[0];
    }
    vp[0] = bound;
    if (n == p.four && !memcmp(v, vp, n * sizeof(*v))) return nullptr;
    Internal in;
    clones::RawScope raw;
    c->RSSetViewports(p.four, v);
    return nullptr;
}

constexpr const char kFourNoRight[] = "a screen texture without the right eye's image",
                     kFourSelfRead[] = "a pixel shader reads the G-buffer in its own pass",
                     kFourNoMap[] = "a view without its live track map", kFourIndirect[] = "an indirect draw",
                     kFourInstances[] = "a draw with instances of its own for both outers",
                     kFourOtherScreen[] = "a pixel shader with screen inputs draws into a target of another size",
                     kFourShare[] = "a pixel shader with screen inputs draws at a part of the viewport (corner layout)",
                     kFourOverlay[] = "an unknown shader lays a texture over the pass's targets",
                     kFourOverlaid[] = "a texture from outside the pass laid over its targets",
                     kFourBonnet[] = "the bonnet reflection of each eye's own (bonnet_from_outer off)",
                     kFourNoVs[] = "a draw without a vertex shader", kFourOther[] = "a draw into a target of another size",
                     kFourLayout[] = "no input layout with the views' step rates",
                     kFourLtTwice[] = "two draws read the live track pass's targets",
                     kFourLtEye[] = "the live track pass's last draw depends on the eye",
                     kFourLtDepth[] = "the live track pass's last draw has a depth target",
                     kFourLtLate[] = "a draw into the live track map after the pass's last draw",
                     kFourMaskDepth[] = "a mask with a depth target", kFourMaskCopy[] = "a mask that cannot be copied";
const char* FourShaderWhy(const fourviews::Shader& s, const char* kind) {
    static char text[256];
    if (s.state == fourviews::State::Pending) {
        g_fourSoft = true;
        return "a shader's patch is being made";
    }
    if (s.state == fourviews::State::Missing)
        snprintf(text, sizeof(text), "a %s that is not known as one of the game's (one of the mod's own, or made before the hooks)", kind);
    else
        snprintf(text, sizeof(text), "%s %s: %s", kind, s.sum, s.why);
    return text;
}
// A draw of the tail that goes out once per eye: the shader that reads more of the eye than the sun's place; null: none.
const char* FourSplitWhy(const fourviews::Shader& vs, const fourviews::Shader* ps) {
    const auto fits = [](const fourviews::Shader& s) { return s.state != fourviews::State::Missing && (s.sun || s.eyeFree); };
    return !fits(vs) ? FourShaderWhy(vs, "vertex shader") : ps && !fits(*ps) ? FourShaderWhy(*ps, "pixel shader") : nullptr;
}
// The rasterizer state and the stages the patches do not cover. Null: none in the way.
const char* FourStateWhy(ID3D11DeviceContext* c) {
    ComPtr<ID3D11RasterizerState> rs;
    c->RSGetState(&rs);
    D3D11_RASTERIZER_DESC rd{};
    if (rs) rs->GetDesc(&rd);
    if (rd.ScissorEnable) return "a scissor rectangle";
    ComPtr<ID3D11GeometryShader> gs;
    ComPtr<ID3D11HullShader> hs;
    c->GSGetShader(&gs, nullptr, nullptr);
    c->HSGetShader(&hs, nullptr, nullptr);
    return gs || hs ? "a geometry or hull shader" : nullptr;
}

// The rows of the camera window a stage's shader reads.
const char* FourCamera(int stage) {
    FourDraws& d = g_fd;
    FourDraws::Window& w = d.win[stage];
    if (!w.fresh) return nullptr;
    fourviews::Rows r;
    const char* why = "?";
    Internal in;
    if (!fourviews::RowsFor(g_g.c1.Get(), g_fd.set, w.b, w.first, w.num, r, &why)) return why;
    (stage ? d.camPs : d.camVs) = stage ? r.ps : r.vs;
    w.fresh = false;
    return nullptr;
}

// A pixel shader that lays a texture over the bound targets: why the four views cannot draw it. own: the pass drew the texture.
const char* FourOverlayWhy(const mvrps::Info& info, bool own) {
    return !info.compositePs || !g_g.psCompositeFour ? kFourOverlay : own ? nullptr : kFourOverlaid;
}
// ... the draw's pixel shader, constants and texture (PSCompositeFour): the pass drew the texture (the game's clouds, into a
// target of half the size), so every view's image of it is in its copy. Null, or why not.
const char* FourOverlay(ID3D11DeviceContext* c, const mvrps::Info& info) {
    Pass& p = g_p;
    ID3D11ShaderResourceView* v = DrawSrv(c, mvrps::kCompositeSlot);
    ComPtr<ID3D11Resource> r;
    if (v) v->GetResource(&r);
    const Copy* src = nullptr;
    for (const Copy& cp : g_copies)
        if (r && cp.orig == r.Get() && cp.used && cp.family && cp.filled && !cp.native && !cp.depth) src = &cp;
    if (const char* why = FourOverlayWhy(info, src != nullptr)) return why;
    if (p.other || (p.corner && p.vpScale != 1)) return kFourShare;
    D3D11_TEXTURE2D_DESC cd{};
    if (src->other) cd = DescOf(FocusTarget(src->orig));
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    v->GetDesc(&sd);
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    sd.Texture2DArray = {0, 1, 0, src->slices};
    auto* arr = static_cast<ID3D11ShaderResourceView*>(CloneViewOf(src->arr.Get(), 2, &sd, sizeof(sd)));
    const float w[2] = {(float)src->tw, (float)(src->other ? cd.Width : p.fw)}, h[2] = {(float)src->th, (float)(src->other ? cd.Height : p.fh)};
    if (!arr || !w[1] || !h[1]) return kFourOverlaid;
    const float aw = (float)src->aw, ah = (float)src->ah;
    // The largest UV as the game's shader has it (1 - 1 / the target's size), at most half a texel inside.
    const auto last = [](float image, float target, float size) { return std::min(image * (1 - 1 / target), image - 0.5f) / size; };
    float rows[8][4] = {};
    for (unsigned k = 0; k < 4; ++k) {
        const int f = k >= 2;
        const float tw = (float)(f ? p.fw : p.w), th = (float)(f ? p.fh : p.h);
        const float uv[4] = {w[f] / aw, h[f] / ah, last(w[f], tw, aw), last(h[f], th, ah)}, at[4] = {1 / tw, 1 / th, (float)kFourSlice[k], 0};
        memcpy(rows[k], uv, sizeof(uv));
        memcpy(rows[4 + k], at, sizeof(at));
    }
    FourDraws& d = g_fd;
    Internal in;
    clones::RawScope raw;
    ID3D11Buffer* cb = g_g.compositeFourCb.Get();
    c->UpdateSubresource(cb, 0, nullptr, rows, 0, 0);
    c->PSSetConstantBuffers(mvrps::kCbSlot, 1, &cb);
    c->PSSetShaderResources(mvrps::kTexBase, 1, &arr);
    sunfx::SetPsRaw(c, d.psBound = g_g.psCompositeFour.Get());
    d.psCb = nullptr;
    d.texOk = false;
    d.texBound = d.overlay = true;
    ++p.composites;
    return nullptr;
}
// The forward pass: the texture behind the game's view as outer R has it (null: outer L's alone).
ID3D11ShaderResourceView* OwnSrv(ID3D11ShaderResourceView* g) {
    for (const SrvClone& e : g_srvClones)
        if (e.game.Get() == g && e.eye == kOwnImage) return e.clone.Get();
    ComPtr<ID3D11Resource> r;
    g->GetResource(&r);
    UINT slice = 0;
    ID3D11Texture2D* own = RightOf(r.Get(), &slice);
    if (!own) return nullptr;
    SrvClone e;
    e.game = g;
    e.eye = kOwnImage;
    if (slice) {
        e.clone = SliceSrv(own, slice, g);
    } else {
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        g->GetDesc(&d);
        e.clone = static_cast<ID3D11ShaderResourceView*>(CloneViewOf(own, 2, &d, sizeof(d)));
    }
    if (!e.clone) return nullptr;
    g_srvClones.push_back(e);
    return e.clone.Get();
}
// ... and as focus eye `eye` has it (CloneSrv).
ID3D11ShaderResourceView* EyeSrv(ID3D11ShaderResourceView* g, int eye) {
    Pass& p = g_p;
    bool held = false;
    if (!eye) return CloneSrv(g, held);
    p.eye = 1;
    clones::SetFocusEye(1);
    ID3D11ShaderResourceView* v = CloneSrv(g, held);
    clones::SetFocusEye(0);
    p.eye = 0;
    return v;
}

// The screen textures of views 1.. for a patched pixel shader.
const char* FourTextures(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    FourDraws& d = g_fd;
    ID3D11ShaderResourceView* tex[kFourTex] = {};
    bool any = false;
    constexpr unsigned kTex = fourviews::kTextures;
    for (unsigned k = 0; k < kTex; ++k) {
        if (!(d.ps->slotMask & (1u << k))) continue;
        any = true;
        ID3D11ShaderResourceView* g = DrawSrv(c, d.ps->slot[k]);
        if (!g) continue;  // the game bound none: every view reads zeros
        if (p.four == 2) {
            if (!(tex[k] = RightSrv(g))) {
                g_fourAt.Texture(g, d.ps->slot[k]);
                return kFourNoRight;
            }
            continue;
        }
        if (k == fourviews::kBonnet && p.live) {
            if (g != d.texIn[k]) {
                ID3D11ShaderResourceView* right = nullptr;
                bool one = false;
                if (!sunfx::BonnetForViews(right, one)) return kFourBonnet;
                if (!right) right = g;
                d.texOut[0][k] = d.texOut[2][k] = right;
                d.texOut[1][k] = one ? right : g;
                d.texIn[k] = g;
            }
            for (unsigned v = 0; v < 3; ++v) tex[v * kTex + k] = d.texOut[v][k];
            continue;
        }
        if (k != mvrps::kLiveTrack && p.live) {
            if (g != d.texIn[k]) {
                if (!(d.texOut[0][k] = OwnSrv(g))) {
                    g_fourAt.Texture(g, d.ps->slot[k]);
                    return kFourNoRight;
                }
                for (int e = 0; e < 2; ++e) d.texOut[1 + e][k] = EyeSrv(g, e);
                d.texIn[k] = g;
            }
            for (unsigned v = 0; v < 3; ++v) tex[v * kTex + k] = d.texOut[v][k];
            p.srvMisses += !d.texOut[1][k] || !d.texOut[2][k];
            continue;
        }
        if (k != mvrps::kLiveTrack) {
            g_fourAt.Texture(g, d.ps->slot[k]);
            return kFourSelfRead;
        }
        if (g != d.mapGame) {
            ComPtr<ID3D11Resource> r;
            g->GetResource(&r);
            D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
            g->GetDesc(&sv);
            ID3D11Texture2D* t = nullptr;
            d.map[0] = RightSrv(g);
            d.map[1] = EarlyMapSrv(0, r.Get(), sv.Format, &t);
            clones::SetFocusEye(1);
            d.map[2] = EarlyMapSrv(1, r.Get(), sv.Format, &t);
            clones::SetFocusEye(0);
            for (ID3D11ShaderResourceView* m : d.map)
                if (!m) {
                    g_fourAt.Texture(g, d.ps->slot[k]);
                    return kFourNoMap;
                }
            d.mapGame = g;
            for (int e = 0; e < 2; ++e) {
                ++g_lts.earlyUsed[e];
                ++g_ltot.earlyUsed[e];
            }
        }
        for (unsigned v = 0; v < 3; ++v) tex[v * kTex + k] = d.map[v];
        p.liveTrackOk = true;
    }
    if (!any || (d.texOk && !memcmp(tex, d.tex, sizeof(tex)) && clones::PsHighSlotsGen() == d.texGen)) return nullptr;
    Internal in;
    clones::RawScope raw;
    c->PSSetShaderResources(mvrps::kTexBase, (p.four - 1) * kTex, tex);
    memcpy(d.tex, tex, sizeof(tex));
    d.texOk = d.texBound = true;
    d.texGen = clones::PsHighSlotsGen();
    return nullptr;
}

// A draw of the tail that takes the sun's place on the screen (or nothing) of the eye from its constants: the right eye's
// now, with the moved sun, its own slice and its own images; the game's own call then is the left eye's.
const char* FourSplit(ID3D11DeviceContext* c, const DrawCall& call) {
    FourDraws& d = g_fd;
    if (const char* why = FourSplitWhy(*d.vs, d.ps)) return why;
    ID3D11RenderTargetView* left[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11RenderTargetView* right[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    UINT n = 0;
    for (const TailCopy& t : g_four.tail)
        if (t.bound) {
            left[n] = t.both.Get();
            right[n++] = t.right.Get();
        }
    ID3D11DeviceContext1* c1 = g_g.c1.Get();
    Internal in;
    clones::RawScope raw;
    if (d.vsBound != d.gameVs) o_vsSet(c, d.gameVs, nullptr, 0);
    d.vsBound = d.gameVs;
    if (d.psBound != d.gamePs) sunfx::SetPsRaw(c, d.gamePs);
    d.psBound = d.gamePs;
    struct Cb {
        ID3D11Buffer* b = nullptr;
        UINT first = 0, num = 0, slot = 0;
        bool set = false;
    } cb[2];
    const char* why = nullptr;
    for (int s = 0; s < 2; ++s) {
        const fourviews::Shader* sh = s ? d.ps : d.vs;
        if (!sh || !sh->sun) continue;
        Cb& k = cb[s];
        k.slot = sh->sunSlot;
        if (s)
            c1->PSGetConstantBuffers1(k.slot, 1, &k.b, &k.first, &k.num);
        else
            c1->VSGetConstantBuffers1(k.slot, 1, &k.b, &k.first, &k.num);
        ID3D11Buffer* moved = fourviews::SunFor(c1, s, k.b, k.first, k.num, sh->sunAt);
        if (!moved) {
            why = "the sun's constants could not be made for the right eye";
            break;
        }
        if (s)
            c->PSSetConstantBuffers(k.slot, 1, &moved);
        else
            c->VSSetConstantBuffers(k.slot, 1, &moved);
        k.set = true;
    }
    constexpr UINT kSrvs = 16;
    ID3D11ShaderResourceView *srv[kSrvs] = {}, *own[kSrvs] = {};
    c->PSGetShaderResources(0, kSrvs, srv);
    for (UINT i = 0; i < kSrvs; ++i) {
        ID3D11ShaderResourceView* r = srv[i] ? RightSrv(srv[i]) : nullptr;
        own[i] = r ? r : srv[i];
    }
    if (!why) {
        c->OMSetRenderTargets(n, right, nullptr);
        c->PSSetShaderResources(0, kSrvs, own);
        ReplayDraw(c, call);
        c->PSSetShaderResources(0, kSrvs, srv);
        c->OMSetRenderTargets(n, left, nullptr);
    }
    for (ID3D11ShaderResourceView* v : srv)
        if (v) v->Release();
    for (int s = 0; s < 2; ++s) {
        Cb& k = cb[s];
        if (k.set && k.num) {
            if (s)
                c1->PSSetConstantBuffers1(k.slot, 1, &k.b, &k.first, &k.num);
            else
                c1->VSSetConstantBuffers1(k.slot, 1, &k.b, &k.first, &k.num);
        } else if (k.set) {
            if (s)
                c->PSSetConstantBuffers(k.slot, 1, &k.b);
            else
                c->VSSetConstantBuffers(k.slot, 1, &k.b);
        }
        if (k.b) k.b->Release();
    }
    if (why) return why;
    g_fourPlain = true;
    ++g_four.st.sunDraws;
    ++g_four.tot.sunDraws;
    return nullptr;
}

// The live track pass draws over what its targets held only where it did not clear them.
void FourFill(ID3D11DeviceContext* c) {
    Internal in;
    clones::RawScope raw;
    for (Copy& cp : g_copies) {
        if (!cp.used || !cp.family || !cp.pending) continue;
        cp.pending = false;
        if (cp.filled) continue;
        cp.filled = true;
        if (!cp.native) c->CopySubresourceRegion(cp.arr.Get(), 0, 0, 0, 0, cp.orig, 0, nullptr);
        c->CopySubresourceRegion(cp.arr.Get(), FourSlice(1), 0, 0, 0, cp.orig, 0, nullptr);
    }
}

// The forward pass's depth is the G-buffer pass's: every view's slice holds the depth its own matrices gave there, so nothing
// goes in.
bool FourGbufDepth(const Copy& cp) {
    if (!cp.depth || g_four.gbuf != g_frame) return false;
    for (const FourTarget& t : g_four.targets)
        if (t.depth && t.orig == cp.orig && t.arr == cp.arr) return true;
    return false;
}
// The images of targets of the forward pass bound since the latest draw, view by view: outer L's from the game's texture,
// the others from their own (a target of another size, whose image outer R has no copy of: outer L's). Null, or why not.
const char* FourForwardFill(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    for (Copy& cp : g_copies) {
        if (!cp.used || !cp.family || !cp.pending) continue;
        cp.pending = false;
        if (cp.filled) continue;
        cp.filled = true;
        if (FourGbufDepth(cp)) continue;
        clones::RawScope raw;
        const bool ms = cp.desc.SampleDesc.Count > 1;
        if (cp.native) {  // multisampled: a color is drawn from scratch, a depth starts far (FillCopyAt)
            for (UINT v = 1; v < 4 && cp.depth && ms; ++v)
                if (!ClearFocusDepth(c, cp, kFourSlice[v])) return "the views' multisampled depth could not be cleared";
            if (cp.depth) p.focusDepthClears += ms;
            continue;
        }
        const bool corner = cp.aw != cp.desc.Width || cp.ah != cp.desc.Height;
        std::vector<const OtherClear*> clears;
        for (const OtherClear& oc : g_otherClears)
            if (oc.res == cp.orig && oc.depth == cp.depth) clears.push_back(&oc);
        for (unsigned v = 0; v < 4; ++v) {
            const UINT slice = kFourSlice[v];
            if (v && !clears.empty()) {  // cleared in this pass before the copy existed
                for (const OtherClear* oc : clears) {
                    ID3D11View* view = nullptr;
                    if (oc->depth) {
                        D3D11_DEPTH_STENCIL_VIEW_DESC d = oc->dd;
                        if (SliceDesc(d, slice)) view = CloneViewOf(cp.arr.Get(), 1, &d, sizeof(d));
                    } else {
                        D3D11_RENDER_TARGET_VIEW_DESC d = oc->rd;
                        if (SliceDesc(d, slice)) view = CloneViewOf(cp.arr.Get(), 0, &d, sizeof(d));
                    }
                    if (!view) return "no view for a clear of a target of another size";
                    Internal in;
                    if (oc->depth)
                        c->ClearDepthStencilView((ID3D11DepthStencilView*)view, oc->flags, oc->d, oc->s);
                    else
                        c->ClearRenderTargetView((ID3D11RenderTargetView*)view, oc->col);
                }
                ++p.clearFills;
                continue;
            }
            ID3D11Resource* from = cp.orig;
            if (v == 1 && !cp.other && !(from = RightOf(cp.orig))) return kFourNoRight;
            if (v > 1) {
                if (v == 3) clones::SetFocusEye(1);
                from = FocusTarget(cp.orig);
                if (v == 3) clones::SetFocusEye(0);
                if (!from) return "a forward target without a focus clone";
            }
            const D3D11_TEXTURE2D_DESC d = DescOf(from);
            if (d.Format != cp.desc.Format || d.Width > cp.aw || d.Height > cp.ah) return "a view's own target of another size or format";
            if (cp.depth) {
                ComPtr<ID3D11Texture2D> t;
                if (v || corner) {
                    if (FAILED(from->QueryInterface(IID_PPV_ARGS(&t))) || !DepthIn(c, cp, t.Get(), slice, d.Width, d.Height, g_fourDepthIn[v]))
                        return "a view's depth could not go into its slice";
                } else {
                    Internal in;
                    c->CopySubresourceRegion(cp.arr.Get(), 0, 0, 0, 0, from, 0, nullptr);
                }
            } else {
                Internal in;
                for (UINT m = 0; m < cp.desc.MipLevels; ++m)
                    c->CopySubresourceRegion(cp.arr.Get(), D3D11CalcSubresource(m, slice, cp.desc.MipLevels), 0, 0, 0, from, m, nullptr);
            }
            p.copyIns += v != 0;
        }
    }
    return nullptr;
}

// Whether this draw goes by MVR; its shaders are asked for, and what keeps it on four instances is counted.
bool FourByMvr(ID3D11PixelShader* ps, bool patchedPs, bool overlay) {
    Pass& p = g_p;
    FourDraws& d = g_fd;
    if (!p.fourPairs && !p.fourAsk) return false;
    using fourviews::State;
    if (!patchedPs) {
        d.psPair = nullptr;
        d.psPairKnown = false;
    } else if (!d.psPairKnown || !d.psPair || d.psPair->state == State::Pending) {
        d.psPair = &fourviews::PairPs(ps, g_g.dev.Get());
        d.psPairKnown = true;
    }
    const auto pending = [](const fourviews::Shader* s) { return s && s->state == State::Pending; };
    g_pairs.pending += pending(d.vsPair) || pending(d.psPair);
    if (!p.fourPairs) return false;
    const bool ok = !overlay && d.vsPair && d.vsPair->state == State::Ready && (!d.psPair || d.psPair->state == State::Ready);
    for (FourStats* st : {&g_four.st, &g_four.tot}) ++(ok ? st->pairDraws : st->pairNot);
    if (ok) return true;
    const fourviews::Shader* s = d.vsPair && d.vsPair->state != State::Ready ? d.vsPair : d.psPair;
    if (!overlay && !pending(s) && g_pairs.hold <= g_frame) {
        g_pairs.hold = g_frame + 1 + kPairPause;
        if (std::none_of(g_pairs.reasons.begin(), g_pairs.reasons.end(), [&](const Reason& r) { return s && r.text.rfind(s->sum, 0) == 0; }))
            Log("MVR four views: four instances for %llu frames from frame %llu: shader %s has none for Multi-View Rendering (%s)",
                (unsigned long long)kPairPause, (unsigned long long)(g_frame + 1), s ? s->sum : "?", s ? s->why : "unknown");
    }
    AddReason(g_pairs.reasons, overlay ? "a texture laid over the targets" : pending(s) ? "a shader is being made" : s ? std::string(s->sum) + ": " + s->why : "no shader");
    return false;
}

// Before a draw: null when it goes out with every view (or g_fourPlain: as the game's own), else why not.
const char* FourDraw(ID3D11DeviceContext* c, const DrawCall* call) {
    Pass& p = g_p;
    FourDraws& d = g_fd;
    if (!call || call->kind == DrawCall::None) return kFourIndirect;
    if (p.four == 2 && call->instances > 1) return kFourInstances;
    if (!d.vs) return kFourNoVs;
    if (p.lt) FourFill(c);
    if (p.live && FourEffect()) return kFourEffect;
    if (p.live)
        if (const char* why = FourForwardFill(c)) return why;
    // PSSetShader binds the game's shader: ours goes back over it.
    using fourviews::State;
    ID3D11PixelShader* ps = sunfx::CurrentPs(c);
    const uint32_t sets = sunfx::PsSets();
    if (!d.psKnown || ps != d.gamePs || sets != d.psSets) {
        d.psBound = !d.psKnown || sets != d.psSets ? ps : d.psBound;
        d.gamePs = ps;
        d.psSets = sets;
        d.psKnown = true;
        const bool wantPair = p.fourPairs || p.fourAsk;
        if (ps) {
            fourviews::PsAndPair(ps, g_g.dev.Get(), wantPair, d.ps, d.psPair);
            d.psPairKnown = wantPair;
        } else {
            d.ps = nullptr;
            d.psPair = nullptr;
            d.psPairKnown = true;
        }
        d.psInfo = (p.live && ps) ? mvrps::InfoOfRt(ps) : mvrps::Info{};
    } else if (d.ps && d.ps->state == State::Pending) {
        const bool wantPair = p.fourPairs || p.fourAsk;
        fourviews::PsAndPair(ps, g_g.dev.Get(), wantPair, d.ps, d.psPair);
        d.psPairKnown = wantPair;
    }
    const State vsState = d.vs->state, psState = d.ps ? d.ps->state : State::NotNeeded;
    if (vsState == State::Pending) return FourShaderWhy(*d.vs, "vertex shader");
    if (psState == State::Pending) return FourShaderWhy(*d.ps, "pixel shader");
    const bool lays = p.live && ps && d.psInfo.composite;  // FourOverlay has its own pixel shader
    const bool vsOk = vsState == State::Ready, psOk = lays || psState == State::Ready || psState == State::NotNeeded;
    if (!vsOk || !psOk) {
        if (p.part == PartTail) {
            if (p.vpCheck)
                if (const char* why = FourViewports(c)) return why;
            return FourSplit(c, *call);
        }
        return vsOk ? FourShaderWhy(*d.ps, "pixel shader") : FourShaderWhy(*d.vs, "vertex shader");
    }
    bool overlay = false;
    if (p.live && ps) {
        const mvrps::Info& info = d.psInfo;
        if (info.msDims) return "a pixel shader that reads a multisampled texture's size";
        overlay = info.composite;
        if (overlay)
            if (const char* why = FourOverlay(c, info)) return why;
        if (info.kind == mvrps::Kind::Patched) {
            if (p.other) return kFourOtherScreen;
            if (p.corner && p.vpScale != 1) return kFourShare;
        }
    }
    d.pair = FourByMvr(ps, psState == State::Ready && !overlay, overlay);
    ID3D11VertexShader* wantVs = static_cast<ID3D11VertexShader*>((d.pair ? d.vsPair : d.vs)->patched);
    if (d.vsBound != wantVs) o_vsSet(c, d.vsBound = wantVs, nullptr, 0);
    ID3D11PixelShader* wantPs = psState == State::Ready ? static_cast<ID3D11PixelShader*>((d.pair ? d.psPair : d.ps)->patched) : ps;
    if (!overlay && d.psBound != wantPs) sunfx::SetPsRaw(c, d.psBound = wantPs);
    if (d.vs->camera) {
        if (const char* why = FourCamera(0)) return why;
        if (d.vsCb != d.camVs) o_vsCb(c, mvrvs::kCbSlot, 1, &(d.vsCb = d.camVs));
    }
    if (psState == State::Ready && !overlay) {
        if (d.ps->camera) {
            if (const char* why = FourCamera(1)) return why;
            d.psCb = d.camPs;
        } else if (!d.psCb) {
            d.psCb = d.base.ps;
        }
        if (DrawCb3(c) != d.psCb) {
            Internal in;
            c->PSSetConstantBuffers(mvrps::kCbSlot, 1, &d.psCb);
        }
        if (d.ps->slotMask)
            if (const char* why = FourTextures(c)) return why;
    }
    if (p.vpCheck || (p.corner && d.vpOwn != d.pair))
        if (const char* why = FourViewports(c)) return why;
    d.twin = nullptr;
    if (fourviews::HasLayouts()) {
        if (o_iaLayout) {
            d.layout = g_layout;
        } else {
            c->IAGetInputLayout(&d.layout);
            if (d.layout) d.layout->Release();
        }
        const unsigned views = d.pair ? 2u : 4u;
        const uint32_t lgen = fourviews::LayoutGen();
        if (!d.layoutCached || d.layout != d.layoutKey || views != d.layoutViews || lgen != d.layoutGen) {
            bool failed = false;
            d.layoutTwin = fourviews::Layout(d.layout, views, g_g.dev.Get(), failed);
            d.layoutKey = d.layout;
            d.layoutViews = views;
            d.layoutGen = lgen;
            d.layoutFailed = failed;
            d.layoutCached = true;
        }
        if (d.layoutFailed) return kFourLayout;
        d.twin = d.layoutTwin;
    }
    for (FourStats* st : {&g_four.st, &g_four.tot}) ++(p.part == PartTail ? st->tailDraws : p.lt ? st->ltDraws : p.live ? st->fwdDraws : st->draws);
    ++p.draws;
    p.otherDraws += p.other;
    return nullptr;
}

// ---- the tail: the sun's masks

void FourTailClose(ID3D11DeviceContext* c) {
    if (g_p.part != PartTail) return;
    const bool in4 = g_p.four != 0;
    FourLeave(c);
    if (in4) RestoreSlot3(c);
    t_pass = false;
    Internal in;
    clones::RawScope raw;
    for (TailCopy& t : g_four.tail) {
        if (t.bound) c->CopySubresourceRegion(t.orig, 0, 0, 0, 0, t.arr.Get(), 0, nullptr);
        t.bound = false;
    }
}

bool TailFits(ID3D11RenderTargetView* v, ComPtr<ID3D11Resource>& r, D3D11_TEXTURE2D_DESC& d, D3D11_RENDER_TARGET_VIEW_DESC& vd) {
    v->GetResource(&r);
    bool ok = false;
    d = DescOf(r.Get(), &ok);
    v->GetDesc(&vd);
    return ok && d.ArraySize == 1 && d.SampleDesc.Count == 1 && d.MipLevels == 1 && vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D;
}
TailCopy* TailCopyOf(ID3D11DeviceContext* c, ID3D11RenderTargetView* v) {
    ComPtr<ID3D11Resource> r;
    D3D11_TEXTURE2D_DESC d{};
    D3D11_RENDER_TARGET_VIEW_DESC vd{};
    if (!TailFits(v, r, d, vd)) return nullptr;
    TailCopy* t = nullptr;
    for (TailCopy& e : g_four.tail)
        if (e.orig == r.Get()) t = &e;
    if (!t) {
        for (TailCopy& e : g_four.tail)
            if (!e.used && g_four.tail.size() >= 4) t = &e;  // of a texture the game no longer draws
        if (!t && g_four.tail.size() >= 8) return nullptr;
        if (!t) t = &g_four.tail.emplace_back();
    }
    if (!t->arr || t->orig != r.Get() || t->fmt != vd.Format || !SameLayout(t->desc, d)) {
        *t = TailCopy{};
        t->orig = r.Get();
        t->desc = d;
        t->fmt = vd.Format;
        D3D11_TEXTURE2D_DESC a = d;
        a.ArraySize = 2;
        a.MiscFlags = 0;
        a.BindFlags |= D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        D3D11_RENDER_TARGET_VIEW_DESC both{}, right{};
        both.Format = right.Format = vd.Format;
        both.ViewDimension = right.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        both.Texture2DArray = {0, 0, 2};
        right.Texture2DArray = {0, 1, 1};
        if (FAILED(g_g.dev->CreateTexture2D(&a, nullptr, &t->arr)) ||
            FAILED(g_g.dev->CreateRenderTargetView(t->arr.Get(), &both, &t->both)) ||
            FAILED(g_g.dev->CreateRenderTargetView(t->arr.Get(), &right, &t->right))) {
            *t = TailCopy{};
            return nullptr;
        }
    }
    if (!t->used) {  // a mask may be drawn over what it held
        Internal in;
        clones::RawScope raw;
        for (UINT s = 0; s < 2; ++s) c->CopySubresourceRegion(t->arr.Get(), s, 0, 0, 0, r.Get(), 0, nullptr);
        t->used = true;
    }
    return t;
}

// A bind of the tail: a mask's copy for both outers in its place (true), or the game's views as they are.
bool FourTailBind(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv,
                  ID3D11RenderTargetView** rtvOut, ID3D11DepthStencilView** dsvOut) {
    Pass& p = g_p;
    FourTailClose(c);
    bool any = false, outer = dsv && OuterSize(dsv);
    for (UINT i = 0; i < n && rtv; ++i)
        if (rtv[i]) {
            any = true;
            outer = outer || OuterSize(rtv[i]);
        }
    if (outer || (!any && !dsv)) return false;  // the G-buffer again (a draw there fails the pass), or an unbind
    const char* why = dsv ? kFourMaskDepth : nullptr;
    g_fourAt = FourAt{};
    g_fourAt.draw = g_four.draw;
    if (why) g_fourAt.Texture(dsv, -1);
    UINT w = 0, h = 0;
    for (UINT i = 0; i < n && !why; ++i) {
        rtvOut[i] = nullptr;
        if (!rtv[i]) continue;
        TailCopy* t = TailCopyOf(c, rtv[i]);
        if (!t) {
            g_fourAt.Texture(rtv[i], -1);
            why = kFourMaskCopy;
            break;
        }
        t->bound = true;
        rtvOut[i] = t->both.Get();
        w = t->desc.Width;
        h = t->desc.Height;
    }
    if (!why) {
        ReleasePassRefs(p);
        g_g.c1->VSGetConstantBuffers1(mvrvs::kCbSlot, 1, &p.slot3, &p.slot3First, &p.slot3Num);
        c->PSGetConstantBuffers(mvrps::kCbSlot, 1, &p.psSlot3);
        t_pass = true;
        why = FourEnter(c, 2, w, h);
        if (why) t_pass = false;
    }
    if (why) {
        for (TailCopy& t : g_four.tail) t.bound = false;
        p.fourTail = false;
        FourStop(why, true);
        return false;
    }
    *dsvOut = nullptr;
    return true;
}

// The rest of the pass the old way. Main part: focus L as view 1 of the same copies (or, where the pass drew the outers
// only, nothing); tail: the game's targets.
void FourFallBack(ID3D11DeviceContext* c, const char* why) {
    Pass& p = g_p;
    ID3D11VertexShader* vs = g_fd.gameVs;
    FourStop(why, true);
    if (p.part == PartTail) {
        ID3D11RenderTargetView* rt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, nullptr);
        ID3D11RenderTargetView* game[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            for (const TailCopy& t : g_four.tail)
                if (rt[i] && t.both.Get() == rt[i]) {
                    D3D11_RENDER_TARGET_VIEW_DESC d{};
                    d.Format = t.fmt;
                    d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                    ComPtr<ID3D11Texture2D> tex;
                    if (SUCCEEDED(t.orig->QueryInterface(IID_PPV_ARGS(&tex))))
                        game[i] = static_cast<ID3D11RenderTargetView*>(CloneViewOf(tex.Get(), 0, &d, sizeof(d)));
                }
        FourTailClose(c);
        {
            Internal in;
            clones::RawScope raw;
            c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, game, nullptr);
        }
        for (ID3D11RenderTargetView* v : rt)
            if (v) v->Release();
        p.fourTail = false;
        return;
    }
    if (p.fourOuters) {
        PassFailed(p, "the two outers' live track pass ended early");
        EndMvr(c, true);
        return;
    }
    FourLeave(c);
    for (Copy& cp : g_copies)
        if (cp.used && cp.family && (!p.live || !cp.pending || FourGbufDepth(cp))) {  // drawn or cleared already
            cp.filled = true;
            cp.pending = false;
        }
    if (p.live) {  // the old way's rows, of the bound targets' size
        BuildRows(p, g_win[p.eye]);
        UploadRows(c);
        float r[dxbc::kMvrPsRows][4];
        PsRows(p, r);
        Internal in;
        c->UpdateSubresource(g_g.psRowsCb.Get(), 0, nullptr, r, 0, 0);
        p.viewSlice = 1;
    }
    Internal in;
    ID3D11Buffer* cb = g_g.rowsCb.Get();
    o_vsCb(c, mvrvs::kCbSlot, 1, &cb);
    if (p.forward) {
        cb = g_g.psRowsCb.Get();
        c->PSSetConstantBuffers(mvrps::kCbSlot, 1, &cb);
    }
    p.vsPatched = mvrvs::IsPatchedRt(vs);
    p.vpCheck = true;
    if (p.inst) NoteLayout(c);
    if (p.paused) {  // the game's viewport stays until its own targets are bound again
    } else if (p.inst) {
        SetPassViewport(c, true);
    } else if (p.corner) {
        p.vpOuter = !p.vsPatched;
        if (p.vsPatched) SetPassViewport(c, true);
    }
    if (!p.forward && p.vsPatched && SetViews(c, 2)) p.views = 2;
}

void FourFault(const char* where, unsigned long code);  // below
// An exception in the four views' code costs them, not MVR: the rest of the pass goes the old way.
template <class F>
void FourGuard(const char* where, F&& f) {
    unsigned long code = 0;
    __try {
        f();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        FourFault(where, code);
    }
}

void FourFault(const char* where, unsigned long code) {
    t_internal = false;
    g_fourPlain = false;
    g_fourSoft = false;
    g_four.fault = true;
    Log("MVR four views: ERROR: exception 0x%08lX in %s (frame %llu)", code, where, (unsigned long long)g_frame);
    ID3D11DeviceContext* c = Imm();
    if (g_p.part == PartNone || !c) return FourStop("an exception");
    if (!Guard([&] { FourFallBack(c, "an exception"); })) {
        t_internal = false;
        g_p.four = 0;
        g_p.fourTail = false;
        Fail(where, code);
    }
}

// The draw's number and shaders into g_fourAt; the texture stays when the draw's checks set one.
void FourHere() {
    g_fourAt.draw = g_four.draw;
    g_fourAt.vs = g_fd.vs ? g_fd.vs->sum : "";
    g_fourAt.ps = g_fd.ps ? g_fd.ps->sum : "";
    if (g_fourAt.slot < 0) g_fourAt.w = g_fourAt.h = 0;
}
// From BeforeDraw while the draws have several views.
void FourBeforeDraw(ID3D11DeviceContext* c, const DrawCall* call) {
    g_fourPlain = false;
    FourGuard("a draw", [&] {
        ++g_four.draw;
        if (g_testFourFault > 0 && --g_testFourFault == 0) *(volatile int*)nullptr = 0;
        if (g_p.paused) {
            FourHere();
            ComPtr<ID3D11RenderTargetView> rt;
            ComPtr<ID3D11DepthStencilView> ds;
            c->OMGetRenderTargets(1, &rt, &ds);
            g_fourAt.Texture(rt ? static_cast<ID3D11View*>(rt.Get()) : ds.Get(), -1);
            return FourFallBack(c, kFourOther);
        }
        if (g_p.lt && FourLtLast(c, call)) return;
        g_fourAt.slot = -1;
        g_fourAt.w = 0;
        if (const char* why = FourDraw(c, call)) {
            FourHere();
            FourFallBack(c, why);
        }
    });
}
bool FourPass(ID3D11DeviceContext* c) { return t_pass && !t_internal && g_p.four && !g_fourPlain && c == Imm(); }
// mvr_state_track 2: what a draw with several views goes out with against what this module believes is bound. The module's own
// work between two draws of the game (a display's second draw, a depth pass) must leave all of it as it was.
void FourVerify(ID3D11DeviceContext* c) {
    const Pass& p = g_p;
    const FourDraws& d = g_fd;
    if (!d.psKnown || !g_g.c1) return;
    std::string bad;
    const auto add = [&](bool wrong, const char* what) {
        if (wrong) bad += (bad.empty() ? "" : ", ") + std::string(what);
    };
    ComPtr<ID3D11VertexShader> vs;
    c->VSGetShader(&vs, nullptr, nullptr);
    add(vs.Get() != d.vsBound, "vertex shader");
    add(GetPs(c) != d.psBound, "pixel shader");
    add(sunfx::CurrentPs(c) != d.gamePs, "the game's pixel shader");
    ComPtr<ID3D11Buffer> b;
    c->VSGetConstantBuffers(mvrvs::kCbSlot, 1, &b);
    add(b.Get() != (p.fourOne ? g_g.keyRows.Get() : d.vsCb), "VS slot 3");
    if (d.ps && d.ps->state == fourviews::State::Ready && !d.overlay) add(GetCb3(c) != d.psCb, "PS slot 3");
    for (int s = 0; s < 2; ++s) {
        ComPtr<ID3D11Buffer> w;
        UINT first = 0, num = 0;
        if (s)
            g_g.c1->PSGetConstantBuffers1(fourviews::kCameraSlot, 1, &w, &first, &num);
        else
            g_g.c1->VSGetConstantBuffers1(fourviews::kCameraSlot, 1, &w, &first, &num);
        add(w.Get() != d.win[s].b || (w && first != d.win[s].first), s ? "PS slot 12" : "VS slot 12");
    }
    UINT n = 0;
    c->RSGetViewports(&n, nullptr);
    add(n != p.four, "viewports");
    for (unsigned k = 0; k < fourviews::kTextures && d.ps && d.ps->state == fourviews::State::Ready && !d.overlay; ++k)
        if (d.ps->slot[k] != mvrps::kNoSlot) {
            add(GetSrv(c, d.ps->slot[k]) != clones::PsView(c, d.ps->slot[k]), "a screen texture");
            for (unsigned v = 0; v + 1 < p.four; ++v)
                add(d.texOk && GetSrv(c, mvrps::kTexBase + v * fourviews::kTextures + k) != d.tex[v * fourviews::kTextures + k], "a view's texture");
        }
    ++g_trk.fourChecks;
    if (bad.empty()) return;
    if (++g_trk.misFour + g_trkTot.misFour <= 5)
        Log("MVR four views: WARNING: draw %u of outer L's %s pass goes out with another state than the module bound (frame %llu): %s",
            g_four.draw, FourPassName(), (unsigned long long)g_frame, bad.c_str());
}
// The shaders and the layout of the draw going out: with one view alone those of four instances.
void FourOneShaders(ID3D11DeviceContext* c, bool pair) {
    FourDraws& d = g_fd;
    if (!d.pair) return;
    o_vsSet(c, d.vsBound = static_cast<ID3D11VertexShader*>((pair ? d.vsPair : d.vs)->patched), nullptr, 0);
    if (d.psPair) sunfx::SetPsRaw(c, d.psBound = static_cast<ID3D11PixelShader*>((pair ? d.psPair : d.ps)->patched));
    bool failed = false;
    if (d.layout) d.twin = fourviews::Layout(d.layout, pair ? 2 : 4, g_g.dev.Get(), failed);
}
template <class F>
void WithFour(ID3D11DeviceContext* c, F&& draw) {
    if (g_trackMode == 2 || g_testVerify) FourVerify(c);
    bool pair = g_fd.pair && !g_p.fourOne;
    if (pair && g_p.views != 2) {
        const unsigned failures = g_p.viewsFailures;
        if (!g_testPairFault && SetViews(c, 2)) {
            g_p.views = 2;
        } else {  // four instances draw the same
            g_p.viewsFailures = failures;
            Internal in;
            FourOneShaders(c, false);
            pair = g_fd.pair = false;
            g_p.fourPairs = g_pairs.ready = false;
            g_pairs.failed = true;
            Log("MVR four views: WARNING: the driver refused to switch the views for a draw (frame %llu); four instances from now on",
                (unsigned long long)g_frame);
        }
    }
    if (!pair) OneViewNow(c);
    ID3D11InputLayout *const twin = g_fd.twin, *const own = g_fd.layout;
    Internal in;
    if (twin) (o_iaLayout ? o_iaLayout(c, twin) : c->IASetInputLayout(twin));
    draw(pair ? 2 : g_p.four);
    if (twin) (o_iaLayout ? o_iaLayout(c, own) : c->IASetInputLayout(own));
}

// ---- the passes

// Outer L's live track or G-buffer pass begins (StartMvr): whether it draws every view.
bool FourStarts(bool lt) {
    Pass& p = g_p;
    FourState& f = g_four;
    if (f.want != g_frame) return false;
    if (p.live) {
        p.family = p.fourTried = true;
        return true;
    }
    if (!lt && f.lt != g_frame) {
        FourWhyNot(GateG, "outer L's live track pass did not draw every view's map");
        return false;
    }
    if (!lt && (g_ltEarlyFrame[0] != g_frame || g_ltEarlyFrame[1] != g_frame)) {
        FourWhyNot(GateG, "no live track map of focus before outer L's G-buffer pass");
        return false;
    }
    p.family = p.fourTried = true;
    p.fourOuters = lt && g_ltOuters;
    return true;
}
const char* FourBegin(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    g_four.draw = 0;
    if (p.lt && !p.fourOuters && (p.fw != p.w || p.fh != p.h)) {
        g_fourSoft = true;
        return "focus's live track map is not at the game's size (clones_lt_full)";
    }
    if (!p.forward) {
        c->PSGetConstantBuffers(mvrps::kCbSlot, 1, &p.psSlot3);
        p.gbufPsBound = true;
        for (TailCopy& t : g_four.tail) t.used = t.bound = false;
        g_four.kept = false;
        g_four.targets.clear();
        g_four.masks.clear();
    } else if (p.lt) {
        g_four.maps.clear();
    }
    return FourEnter(c, p.fourOuters ? 2 : 4, p.w, p.h);
}

// The G-buffer pass's MVR part went through with every view (EndMvr): focus R's image goes the way of focus L's, outer
// R's stays in its slices until its group.
void FourKeep(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    FourState& f = g_four;
    g_stash[1].valid = false;
    if (p.failed) return;
    p.eye = 1;
    clones::SetFocusEye(1);
    Extract(c);
    clones::SetFocusEye(0);
    p.eye = 0;
    if (p.failed) {
        p.failed = false;
        FourStop(("focus R: " + p.why).c_str());
        return;
    }
    for (Copy& cp : g_copies) {
        if (!cp.used || !cp.family || cp.tw != p.w || cp.th != p.h) continue;
        f.targets.push_back({cp.orig, cp.arr, cp.desc, kFourSlice[1], cp.depth});
    }
    f.kept = p.fourTail = true;
}

// The end of outer L's G-buffer pass (PassEnd): its results count when the tail went through too.
void FourFinish(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    FourState& f = g_four;
    if (!f.kept || !p.fourTail || p.failed || p.lateDraws) return;
    Stash& s = g_stash[1];
    s.nm = 0;
    for (const auto& [res, fmt] : p.masks) {
        for (TailCopy& t : f.tail) {
            if (!t.used || t.orig != res || s.nm >= kMaxMasks) continue;
            StashM& m = s.m[s.nm];
            if (!MaskStash(m, res, t.desc, fmt)) return FourStop("a mask's stash of focus R");
            Internal in;
            clones::RawScope raw;
            c->CopySubresourceRegion(m.tex.Get(), 0, 0, 0, 0, t.arr.Get(), 1, nullptr);
            ++s.nm;
        }
    }
    for (TailCopy& t : f.tail)
        if (t.used) f.masks.push_back({t.orig, t.arr, t.desc, 1, false});
    s.valid = s.n > 0;
    s.corner = p.corner;
    s.frame = g_frame;
    const Win& w = g_win[1];
    s.sx = w.sx;
    s.ox = w.ox;
    s.sy = w.sy;
    s.oy = w.oy;
    for (Stats* st : {&g_st, &g_tot}) {
        ++st->passes[1];
        st->corner[1] += p.corner;
        st->sr[1] += p.sr;
    }
    f.gbuf = g_frame;
    f.g[GateG].softRun = 0;
    ++f.g[GateG].good;
}

// The live track pass at a draw that reads one of its targets (its last draw, in screen space): the MVR part ends, the
// game's own call is outer L's, and the draw goes out once more for every other view on its slices. False: not such a draw.
bool FourLtLast(ID3D11DeviceContext* c, const DrawCall* call) {
    Pass& p = g_p;
    bool reads = false;
    for (UINT s = 0; s < kLtReadSlots && !reads; ++s) {
        ID3D11ShaderResourceView* v = DrawSrv(c, s);
        if (!v) continue;
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        for (const Copy& cp : g_copies) reads = reads || (cp.used && cp.family && cp.orig == r.Get());
    }
    if (!reads) return false;
    const unsigned views = p.four;
    const fourviews::Shader* vs = g_fd.vs;
    ID3D11PixelShader* gamePs = sunfx::CurrentPs(c);
    const fourviews::Shader* ps = gamePs ? &fourviews::Ps(gamePs, g_g.dev.Get()) : nullptr;
    const char* why = !call || call->kind == DrawCall::None ? "an indirect draw reads the live track pass's targets"
                      : !vs || !vs->eyeFree || (ps && !ps->eyeFree)
                          ? kFourLtEye
                          : nullptr;
    {
        ComPtr<ID3D11DepthStencilView> ds;
        c->OMGetRenderTargets(0, nullptr, &ds);
        if (!why && ds) why = kFourLtDepth;
    }
    // Its targets need their copies (bound, but nothing drawn yet).
    if (!why && p.part != PartMvr) why = kFourLtTwice;
    if (why) {
        g_fd.ps = ps;
        g_fourAt.slot = -1;
        FourHere();
        FourFallBack(c, why);
        return true;
    }
    EndMvr(c, true);
    if (p.failed) {
        FourStop(("live track: " + p.why).c_str());
        return true;
    }
    ID3D11RenderTargetView* rt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, nullptr);
    ID3D11ShaderResourceView* sv[kLtReadSlots] = {};
    c->PSGetShaderResources(0, kLtReadSlots, sv);
    const auto copyOf = [](ID3D11View* v) -> Copy* {
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        for (Copy& cp : g_copies)
            if (cp.used && cp.family && cp.orig == r.Get()) return &cp;
        return nullptr;
    };
    for (unsigned v = 1; v < views && !why; ++v) {
        const UINT slice = p.fourOuters ? v : kFourSlice[v];
        ID3D11RenderTargetView* frt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ID3D11ShaderResourceView* fsv[kLtReadSlots] = {};
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT && !why; ++i) {
            if (!rt[i]) continue;
            Copy* cp = copyOf(rt[i]);
            D3D11_RENDER_TARGET_VIEW_DESC d{};
            rt[i]->GetDesc(&d);
            if (cp && SliceDesc(d, slice)) frt[i] = static_cast<ID3D11RenderTargetView*>(CloneViewOf(cp->arr.Get(), 0, &d, sizeof(d)));
            if (!frt[i]) why = "a target of the live track pass's last draw has no copy";
        }
        for (UINT s = 0; s < kLtReadSlots && !why; ++s) {
            Copy* cp = sv[s] ? copyOf(sv[s]) : nullptr;
            fsv[s] = cp ? SliceSrv(cp->arr.Get(), slice, sv[s]) : sv[s];
            if (cp && !fsv[s]) why = "a texture of the live track pass's last draw has no view of its slice";
        }
        if (why) break;
        Internal in;
        clones::RawScope raw;
        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, frt, nullptr);
        c->PSSetShaderResources(0, kLtReadSlots, fsv);
        ReplayDraw(c, *call);
    }
    {
        Internal in;
        clones::RawScope raw;
        c->PSSetShaderResources(0, kLtReadSlots, sv);
        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, nullptr);
    }
    for (ID3D11RenderTargetView* v : rt)
        if (v) {
            ComPtr<ID3D11Resource> r;
            v->GetResource(&r);
            g_four.maps.push_back({r.Get(), nullptr, {}, 0, false, true});  // completed in FourLtEnd
            v->Release();
        }
    for (ID3D11ShaderResourceView* v : sv)
        if (v) v->Release();
    if (why) {
        FourStop(why);
        PassFailed(p, why);
    }
    p.ltDone = true;
    return true;
}

// The end of outer L's live track pass with every view: the maps are where the G-buffer pass reads them.
void FourLtEnd(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    FourState& f = g_four;
    if (p.part == PartMvr) EndMvr(c, true);
    if (!p.fourMain || p.failed) {
        if (!p.fourMain) return;
        return FourStop(("live track: " + p.why).c_str());
    }
    if (p.lateDraws) return FourStop(kFourLtLate);
    std::vector<ID3D11Resource*> last;
    for (const FourTarget& t : f.maps) last.push_back(t.orig);
    f.maps.clear();
    bool shared = false;  // both focus eyes' early runs would draw into one map
    for (Copy& cp : g_copies) {
        if (!cp.used || !cp.family || cp.depth) continue;
        const bool final = std::find(last.begin(), last.end(), cp.orig) != last.end();
        f.maps.push_back({cp.orig, cp.arr, cp.desc, p.fourOuters ? 1u : kFourSlice[1], false, final || last.empty()});
        if (f.forward && cp.native && f.maps.back().last &&
            std::none_of(f.shared.begin(), f.shared.end(), [&](const FourShared& s) { return s.res == cp.orig; }))
            f.shared.push_back({cp.orig, SharedMap});
        if (p.fourOuters) {
            if (f.maps.back().last && !ViewTwinReady(cp.orig)) shared = true;
            continue;
        }
        NoteOrig(cp.orig);  // focus R's clone of it
        if (cp.native) {
            if (FocusSliceOf(cp.orig, 0) != (int)kFourSlice[2] || FocusSliceOf(cp.orig, 1) != (int)kFourSlice[3]) {
                g_fourSoft = true;
                return FourStop("focus's live track maps are not in their slices yet");
            }
            continue;
        }
        for (int e = 0; e < 2; ++e) {
            clones::SetFocusEye(e);
            ID3D11Texture2D* t = FocusViewTarget(cp.orig);
            const int fs = FocusViewSliceOf(cp.orig, e);
            clones::SetFocusEye(0);
            const D3D11_TEXTURE2D_DESC d = DescOf(t);
            if (!t || d.Width != p.w || d.Height != p.h || d.Format != cp.desc.Format || (e && !ViewTwinReady(cp.orig))) {
                g_fourSoft = true;
                return FourStop("no live track map of its own for a focus view yet");
            }
            Internal in;
            clones::RawScope raw;
            c->CopySubresourceRegion(t, fs ? (UINT)fs : 0, 0, 0, 0, cp.arr.Get(), kFourSlice[2 + e], nullptr);
        }
    }
    if (shared) {
        g_fourSoft = true;
        return FourStop("focus R has no live track map of its own yet");
    }
    for (int e = 0; e < 2 && !p.fourOuters; ++e) {
        g_ltMvrFrame[e] = g_ltEarlyFrame[e] = g_frame;
        g_ltJit[e] = LtJitter{g_frame, p.jitterKnown, {p.jit[0], p.jit[1]}};
        for (LtStats* st : {&g_lts, &g_ltot}) {
            ++st->mvrPasses[e];
            ++st->mvrOk[e];
        }
    }
    f.lt = g_frame;
    const double ms = NowMs() - p.t0;
    f.st.ltMs += ms;
    f.tot.ltMs += ms;
}

// ---- outer R's group

// Outer R's images into the game's targets (outer's clones in the corner layout). Its depth is made conservative as focus's
// is: the group's forward pass draws with the engine's own matrices, which round differently.
// own: into outer R's own copies instead, the depth as drawn (a copy that is the image's slice has it).
bool FourGive(ID3D11DeviceContext* c, const std::vector<FourTarget>& list, bool lastOnly, bool own = false) {
    for (const FourTarget& t : list) {
        if (lastOnly && !t.last) continue;
        ID3D11Resource* into = t.orig;
        if (own) {
            UINT slice = 0;
            into = RightOf(t.orig, &slice);
            if (!into) return false;
            if (into == (ID3D11Resource*)t.arr.Get() && slice == t.slice) continue;
            if (slice) return false;  // a slice of another array than the pass drew into
        }
        if (t.depth) {
            DXGI_FORMAT dsvF, srvF;
            DepthFormats(t.desc.Format, dsvF, srvF);
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = srvF;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            sd.Texture2DArray = {0, 1, t.slice, 1};
            D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
            dd.Format = dsvF;
            dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
            ComPtr<ID3D11Texture2D> to;
            if (dsvF == DXGI_FORMAT_UNKNOWN || FAILED(into->QueryInterface(IID_PPV_ARGS(&to)))) return false;
            auto* srv = static_cast<ID3D11ShaderResourceView*>(CloneViewOf(t.arr.Get(), 2, &sd, sizeof(sd)));
            auto* dsv = static_cast<ID3D11DepthStencilView*>(CloneViewOf(to.Get(), 1, &dd, sizeof(dd)));
            if (!srv || !dsv) return false;
            clones::RawScope raw;
            DepthPass(c, srv, dsv, t.desc.Width, t.desc.Height, own ? 0 : DepthBias(), own ? 0 : DepthSlope(), !own && DepthDilate(), nullptr, 0,
                      own ? 0 : DepthMetres());
            continue;
        }
        Internal in;
        clones::RawScope raw;
        const D3D11_TEXTURE2D_DESC a = DescOf(t.arr.Get());
        for (UINT m = 0; m < t.desc.MipLevels; ++m) {
            const D3D11_BOX box{0, 0, 0, std::max(1u, t.desc.Width >> m), std::max(1u, t.desc.Height >> m), 1};
            c->CopySubresourceRegion(into, m, 0, 0, 0, t.arr.Get(), D3D11CalcSubresource(m, t.slice, a.MipLevels), &box);
        }
    }
    return true;
}

// After an exception in the end of outer L's forward pass: slice 0 into the game's targets, unless that was done (`due`).
void FourKeepOuterL(ID3D11DeviceContext* c, bool due) {
    t_internal = false;
    if (!c || !due) return;
    clones::RawScope raw;
    for (const Copy& cp : g_copies) {
        if (!cp.used || !cp.filled || !cp.family || cp.native) continue;
        if (!cp.depth) {
            Internal in;
            BackColor(c, cp);
        } else if (cp.backDsv && cp.depthSrv) {
            DepthPass(c, cp.depthSrv.Get(), cp.backDsv.Get(), cp.desc.Width, cp.desc.Height, 0, 0, false, nullptr, 0);
        } else {
            Internal in;
            c->CopySubresourceRegion(cp.orig, 0, 0, 0, 0, cp.arr.Get(), 0, nullptr);
        }
    }
}

bool FourDrewForward() { return g_four.fwd == g_frame; }
// O3 keep for outer R's CForwardRender (NoteForwardPair): slices 2 and 3 of the forward pass's copies hold its color and
// depth and focus R's.
void FourKeepPair() {
    FourState& f = g_four;
    g_keep = FwdKeep{};
    if (g_fwdT != 2 || g_fwdPairFrame[1] != g_frame || !g_fwdPair[1][0] || !g_fwdPair[1][1] || g_fwdDepth == 1 || g_fwdDepth == 2) return;
    FwdKeep k;
    for (const FourTarget& t : f.own) {
        const D3D11_TEXTURE2D_DESC d = DescOf(t.arr.Get());
        ID3D11Texture2D* clone = FocusTarget(t.orig);
        if (d.SampleDesc.Count != 1 || d.MipLevels != 1 || !clone) continue;
        KeepT& e = k.t[t.depth ? 1 : 0];
        e.orig = t.orig;
        e.arr = t.arr.Get();
        e.clone = clone;
        e.native = t.orig == (ID3D11Resource*)t.arr.Get();
        e.keep0 = !e.native;
        e.keep1 = true;
        e.base = kRightBase;
        k.armed = true;
    }
    if (!k.armed) return;
    k.eye = 1;
    k.frame = g_frame;
    g_keep = k;
    for (KeepStats* st : {&g_ks, &g_kstot}) ++st->armed;
    ID3D11RenderTargetView* rt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* ds = nullptr;
    Imm()->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, &ds);
    KeepBind(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, ds);
    for (ID3D11RenderTargetView* v : rt)
        if (v) v->Release();
    if (ds) ds->Release();
}

// The end of outer L's forward pass with every view, after view 1 went into focus L's clones (LiveEnd): focus R's image goes
// the same way, outer R's into its own copies, on which its group then runs.
void FourForwardOut(ID3D11DeviceContext* c) {
    FourGuard("the end of the forward pass", [&] {
        Pass& p = g_p;
        FourState& f = g_four;
        p.eye = 1;
        clones::SetFocusEye(1);
        ForwardToClones(c);
        clones::SetFocusEye(0);
        p.eye = 0;
        if (p.failed) {
            p.failed = false;
            return FourStop(("focus R: " + p.why).c_str());
        }
        clones::RawScope raw;
        f.halves.clear();
        f.halfClears.clear();
        f.own.clear();
        f.ownPair[0] = f.ownPair[1] = nullptr;
        bool pair = true;
        for (Copy& cp : g_copies) {
            if (!cp.used || !cp.filled || !cp.family) continue;
            if (cp.other) {
                f.halves.push_back({cp.orig, cp.arr, cp.desc, kFourSlice[1], cp.depth});
                continue;
            }
            UINT slice = 0;
            ID3D11Texture2D* own = RightOf(cp.orig, &slice);
            if (!own) return FourStop(kFourNoRight);
            const bool same = own == cp.arr.Get() && slice == kFourSlice[1];
            if (!same && !FourGive(c, {{cp.orig, cp.arr, cp.desc, kFourSlice[1], cp.depth}}, false, true))
                return FourStop("outer R's image could not go into its own copy");
            if (cp.depth && cp.desc.SampleDesc.Count == 1 && g_fwdDepth == 3 && cp.depthSrv) OuterVelocityDepth(c, cp, own, kFourSlice[1]);
            f.own.push_back({own, cp.arr, cp.desc, kFourSlice[1], cp.depth});
            pair = pair && !f.ownPair[cp.depth];
            f.ownPair[cp.depth] = own;
        }
        for (const OtherClear& oc : g_otherClears)
            if (std::none_of(f.halves.begin(), f.halves.end(), [&](const FourTarget& t) { return t.orig == oc.res; })) f.halfClears.push_back(oc);
        f.fwd = g_fwdOk[1] = g_fwdDone[1] = g_frame;
        g_fwdPair[1][0] = pair ? f.ownPair[0] : nullptr;
        g_fwdPair[1][1] = pair ? f.ownPair[1] : nullptr;
        g_fwdPairFrame[1] = g_frame;
        f.g[GateF].softRun = 0;
        ++f.g[GateF].good;
        const double ms = NowMs() - p.t0;
        for (FourStats* st : {&f.st, &f.tot}) {
            ++st->fwd;
            st->fwdMs += ms;
        }
        if (f.tot.fwd == 1)
            Log("MVR four views: outer L's forward pass draws outer R and focus R too from frame %llu; outer R skips the recording and "
                "the rendering of its own",
                (unsigned long long)g_frame);
    });
    g_p.eye = 0;
    clones::SetFocusEye(0);
}

// Outer R's SSAO and lights ran in outer L's group, but its forward pass did not come from there: the images go from its own
// copies into the shared targets, where the rest of its group reads and draws. The lights are in the G-buffer's color
// already, so they must not run again. The depth goes back in FourGive.
void FourGiveLit(ID3D11DeviceContext* c) {
    FourState& f = g_four;
    Internal in;
    clones::RawScope raw;
    for (const FourShared& s : f.shared) {
        if (!(s.in & (SharedG | SharedLit))) continue;
        UINT slice = 0;
        ID3D11Texture2D* own = RightOf(s.res, &slice);
        if (!own) continue;
        const D3D11_TEXTURE2D_DESC d = DescOf(own), to = DescOf(s.res);
        if (d.BindFlags & D3D11_BIND_DEPTH_STENCIL) continue;
        for (UINT m = 0; m < d.MipLevels; ++m)
            c->CopySubresourceRegion(s.res, D3D11CalcSubresource(m, 0, to.MipLevels), 0, 0, 0, own, D3D11CalcSubresource(m, slice, d.MipLevels),
                                     nullptr);
    }
    f.litGiven = g_frame;
    ++f.st.litGiven;
    ++f.tot.litGiven;
}

// Outer R's tasks: true = skip it, outer L's passes drew what it draws.
bool FourSkipsR(uintptr_t vt) {
    FourState& f = g_four;
    if (f.observe) {
        if (vt != g_phase1Vt) return false;
        const FourGate& g = f.g[GateG];
        const std::string why = g.whyFrame == g_frame && !g.why.empty() ? g.why : "outer L's passes were not watched";
        for (FourStats* st : {&f.st, &f.tot}) {
            ++st->frames;
            if (g.okFrame == g_frame)
                ++st->would;
            else
                AddReason(st->reasons, why);
            if (!f.forward) continue;
            const FourGate& gf = f.g[GateF];
            if (g.okFrame == g_frame && gf.okFrame == g_frame)
                ++st->fwdWould;
            else
                AddReason(st->fwdReasons, gf.okFrame == g_frame ? "the G-buffer pass could not" :
                          gf.whyFrame == g_frame && !gf.why.empty() ? gf.why : "outer L's forward pass was not watched");
        }
        return false;
    }
    if (g_ltBuildVt && vt == g_ltBuildVt) {
        if (f.lt != g_frame) return false;
        f.ltSkip = g_frame;
        return true;
    }
    if (g_ltRenderVt && vt == g_ltRenderVt) {
        if (f.ltSkip != g_frame) return false;
        const double t0 = NowMs();
        FourGive(Imm(), f.maps, true, f.fwd == g_frame && !f.maps.empty() && RightOf(f.maps[0].orig));
        const double ms = NowMs() - t0;
        f.st.giveMs += ms;
        f.tot.giveMs += ms;
        return true;
    }
    if (vt == g_buildVt) {
        if (f.gbuf != g_frame) return false;
        f.buildSkip = g_frame;
        return true;
    }
    if (vt == g_ssaoVt || vt == g_phase2Vt) return f.litGiven == g_frame || f.fwd == g_frame;
    if ((g_phase3Vt && vt == g_phase3Vt) || (g_phase3BuildVt && vt == g_phase3BuildVt)) return f.fwd == g_frame;
    if (vt != g_phase1Vt) return false;
    for (FourStats* st : {&f.st, &f.tot}) {
        ++st->frames;
        if (!f.forward || f.fwd == g_frame) continue;
        const FourGate& gf = f.g[GateF];
        AddReason(st->fwdReasons, f.buildSkip != g_frame ? "the G-buffer pass did not" :
                  gf.whyFrame == g_frame && !gf.why.empty() ? gf.why : "outer L's forward pass did not draw outer R");
    }
    if (f.buildSkip != g_frame) {
        const FourGate& g = f.g[GateG];
        const std::string why = g.whyFrame == g_frame && !g.why.empty() ? g.why : "outer L's G-buffer pass did not draw outer R";
        AddReason(f.st.reasons, why);
        AddReason(f.tot.reasons, why);
        return false;
    }
    const double t0 = NowMs();
    gpu::SpanBegin(gpu::CopyBackR);
    if (f.fwd == g_frame) {  // its G-buffer, SSAO, lights and forward image are in its own copies
        FourGive(Imm(), f.masks, false);
        FourGive(Imm(), f.halves, false);
        Internal in;
        clones::RawScope raw;
        for (const OtherClear& oc : f.halfClears) {
            ComPtr<ID3D11Texture2D> t;
            if (FAILED(oc.res->QueryInterface(IID_PPV_ARGS(&t)))) continue;
            if (oc.depth) {
                if (auto* v = (ID3D11DepthStencilView*)CloneViewOf(t.Get(), 1, &oc.dd, sizeof(oc.dd))) Imm()->ClearDepthStencilView(v, oc.flags, oc.d, oc.s);
            } else if (auto* v = (ID3D11RenderTargetView*)CloneViewOf(t.Get(), 0, &oc.rd, sizeof(oc.rd))) {
                Imm()->ClearRenderTargetView(v, oc.col);
            }
        }
    } else {
        if (!FourGive(Imm(), f.targets, false) || !FourGive(Imm(), f.masks, false)) FourStop("outer R's depth could not go back");
        if (f.lit == g_frame) FourGiveLit(Imm());
    }
    gpu::SpanEnd(gpu::CopyBackR);
    const double ms = NowMs() - t0;
    for (FourStats* st : {&f.st, &f.tot}) {
        ++st->ran;
        st->giveMs += ms;
    }
    if (f.tot.ran == 1)
        Log("MVR four views: outer L's passes draw outer R and focus R too from frame %llu; outer R skips the recording and "
            "the rendering of its live track and G-buffer passes",
            (unsigned long long)g_frame);
    return true;
}

// ---- watching

// Every condition of the passes with four views, looked at while they draw the old way; all obstacles are counted, not only
// the first.
void FourLookNote(const std::string& why) {
    FourState& f = g_four;
    FourLook& l = f.look;
    ++l.blocks;
    FourNote(l.fwd ? "forward" : l.lt ? "live track" : l.tail ? "G-buffer (masks)" : "G-buffer", why, &g_fourAt, false, true);
    FourGate& g = f.g[l.fwd ? GateF : GateG];
    if (g.watchBad.empty()) g.watchBad = why;
    if (f.observe) FourWhyNot(l.fwd ? GateF : GateG, why);
}
bool Has(const std::vector<ID3D11Resource*>& v, ID3D11Resource* r) { return std::find(v.begin(), v.end(), r) != v.end(); }

void FourLookBind(UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    FourLook& l = g_four.look;
    l.bound.clear();
    l.late = l.other = l.fraction = false;
    bool outer = false;
    ID3D11View* first = nullptr;
    const auto target = [&](ID3D11View* v) {
        if (!v) return;
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        const D3D11_TEXTURE2D_DESC d = SeenDescOf(r.Get());
        outer = outer || (d.Width == l.w && d.Height == l.h);
        l.bound.push_back(r.Get());
        if (!first) first = v;
        if (!l.tail && !l.fwd && d.SampleDesc.Count != 1 && d.Width == l.w && d.Height == l.h) {
            g_fourAt.Texture(v, -1);
            FourLookNote("a multisampled target");
        }
    };
    g_fourAt = FourAt{};
    g_fourAt.draw = g_four.draw;
    target(dsv);
    for (UINT i = 0; i < n && rtv; ++i) target(rtv[i]);
    if (l.bound.empty()) return;
    if (l.fwd) {
        if (outer) {
            l.began = true;
            return;
        }
        if (!l.began) return l.bound.clear();
        UINT tw = 0, th = 0, cw = 0, ch = 0;
        const char* why = g_p.live && g_p.part == PartMvr ? OtherWhy(n, rtv, dsv, tw, th, cw, ch) : "not in the pass's part with focus";
        l.other = why != nullptr;
        l.half.insert(l.half.end(), l.bound.begin(), l.bound.end());
        l.otherWhy = why ? why : "";
        l.fraction = true;
        g_fourAt.Texture(first, -1);
        return;
    }
    const std::vector<ID3D11Resource*>& own = l.lt ? l.map : l.g;
    if (outer) {
        l.late = l.tail;
        if (!l.tail) (l.lt ? l.map : l.g).insert((l.lt ? l.map : l.g).end(), l.bound.begin(), l.bound.end());
        return;
    }
    if (own.empty()) {  // before the pass's own targets: the old way waits for them too
        l.bound.clear();
        return;
    }
    if (l.lt) {
        l.other = true;
        g_fourAt.Texture(first, -1);
        return;
    }
    l.tail = true;
    l.cams.clear();
    if (dsv) {
        g_fourAt.Texture(dsv, -1);
        FourLookNote(kFourMaskDepth);
    }
    for (UINT i = 0; i < n && rtv; ++i) {
        ComPtr<ID3D11Resource> r;
        D3D11_TEXTURE2D_DESC d{};
        D3D11_RENDER_TARGET_VIEW_DESC vd{};
        if (rtv[i] && !TailFits(rtv[i], r, d, vd)) {
            g_fourAt.Texture(rtv[i], -1);
            FourLookNote(kFourMaskCopy);
        }
        if (r) l.mask.push_back(r.Get());
    }
}

void FourLookDraw(ID3D11DeviceContext* c, const DrawCall* call) {
    FourState& f = g_four;
    FourLook& l = f.look;
    using fourviews::Shader;
    using fourviews::State;
    ++f.draw;
    if (l.bound.empty()) return;  // into nothing, or before the pass's own targets
    ++l.draws;
    ID3D11Device* dev = g_g.dev.Get();
    ID3D11VertexShader* gameVs = nullptr;
    c->VSGetShader(&gameVs, nullptr, nullptr);
    if (gameVs) gameVs->Release();
    ID3D11PixelShader* gamePs = sunfx::CurrentPs(c);
    const Shader none;
    const Shader& vs = gameVs ? fourviews::Vs(gameVs, dev) : none;
    const Shader* ps = gamePs ? &fourviews::Ps(gamePs, dev) : nullptr;
    const FourAt target = g_fourAt;  // of the bind
    g_fourAt = FourAt{};
    g_fourAt.draw = f.draw;
    g_fourAt.vs = vs.sum;
    g_fourAt.ps = ps ? ps->sum : "";
    if (l.other) {
        g_fourAt.w = target.w;
        g_fourAt.h = target.h;
        g_fourAt.fmt = target.fmt;
        return FourLookNote(l.otherWhy.empty() ? kFourOther : kFourOther + (": " + l.otherWhy));
    }
    if (l.late) return FourLookNote("a draw into the G-buffer after the masks");
    if (!call || call->kind == DrawCall::None) return FourLookNote(kFourIndirect);
    if (!gameVs) return FourLookNote(kFourNoVs);
    const auto read = [&](UINT slot, ComPtr<ID3D11Resource>& r) {
        ID3D11ShaderResourceView* v = DrawSrv(c, slot);
        r.Reset();
        if (v) v->GetResource(&r);
        return v;
    };
    ComPtr<ID3D11Resource> r;
    if (vs.state == State::Pending || (ps && ps->state == State::Pending)) {
        ++l.pending;
        return;
    }
    if (l.lt) {
        bool reads = false;
        for (UINT s = 0; s < kLtReadSlots && !reads; ++s) reads = read(s, r) && Has(l.map, r.Get());
        if (reads) {
            if (!vs.eyeFree || (ps && !ps->eyeFree)) FourLookNote(kFourLtEye);
            ComPtr<ID3D11DepthStencilView> ds;
            c->OMGetRenderTargets(0, nullptr, &ds);
            if (ds) FourLookNote(kFourLtDepth);
            if (l.done) FourLookNote(kFourLtTwice);
            l.done = true;
            return;
        }
        if (l.done) return FourLookNote(kFourLtLate);
    }
    if (l.fwd && FourEffect()) FourLookNote(kFourEffect);
    if (l.fwd && gamePs) {
        const mvrps::Info info = mvrps::InfoOfRt(gamePs);
        if (info.msDims) return FourLookNote("a pixel shader that reads a multisampled texture's size");
        if (info.composite) {
            if (const char* why = FourOverlayWhy(info, read(mvrps::kCompositeSlot, r) && Has(l.half, r.Get()))) FourLookNote(why);
            return;
        }
        if (info.kind == mvrps::Kind::Patched && l.fraction) FourLookNote(kFourOtherScreen);
        if (info.kind == mvrps::Kind::Patched && g_p.corner && g_p.vpScale != 1) FourLookNote(kFourShare);
    }
    const bool vsOk = vs.state == State::Ready, psOk = !ps || ps->state == State::Ready || ps->state == State::NotNeeded;
    if (const char* why = FourStateWhy(c)) FourLookNote(why);
    if (l.tail && call->instances > 1) FourLookNote(kFourInstances);
    if (!vsOk || !psOk) {
        if (l.tail) {
            if (const char* why = FourSplitWhy(vs, ps)) FourLookNote(why);
        } else {
            if (!vsOk) FourLookNote(FourShaderWhy(vs, "vertex shader"));
            if (!psOk) FourLookNote(FourShaderWhy(*ps, "pixel shader"));
        }
        return;
    }
    for (int stage = 0; stage < 2 && g_g.c1; ++stage) {
        if (stage ? !ps || ps->state != State::Ready || !ps->camera : !vs.camera) continue;
        FourLook::Cam w{};
        if (stage)
            g_g.c1->PSGetConstantBuffers1(fourviews::kCameraSlot, 1, &w.b, &w.first, &w.num);
        else
            g_g.c1->VSGetConstantBuffers1(fourviews::kCameraSlot, 1, &w.b, &w.first, &w.num);
        if (!w.b) {
            FourLookNote("no camera constants bound");
            continue;
        }
        w.b->Release();
        if (std::none_of(l.cams.begin(), l.cams.end(),
                         [&](const FourLook::Cam& o) { return o.b == w.b && o.first == w.first && o.num == w.num; }))
            l.cams.push_back(w);
        if (l.cams.size() > fourviews::kMaxWindows) FourLookNote("more camera windows in a pass than expected");
    }
    const auto BonnetWhy = [&]() -> const char* {
        ID3D11ShaderResourceView* right = nullptr;
        bool one = false;
        return !l.fwd ? kFourNoRight : sunfx::BonnetForViews(right, one) ? nullptr : kFourBonnet;
    };
    for (unsigned k = 0; k < fourviews::kTextures && ps && ps->state == State::Ready; ++k) {
        if (ps->slot[k] == mvrps::kNoSlot) continue;
        ID3D11ShaderResourceView* v = read(ps->slot[k], r);
        if (!v) continue;
        const auto shared = [&] {
            return std::any_of(g_four.shared.begin(), g_four.shared.end(), [&](const FourShared& s) { return s.res == r.Get(); });
        };
        const auto kept = [&] {
            return std::any_of(g_four.maps.begin(), g_four.maps.end(), [&](const FourTarget& t) { return t.orig == r.Get(); });
        };
        const bool map = Has(l.map, r.Get()) || (l.fwd && kept());
        if (k == mvrps::kLiveTrack && !l.fwd && map && !Has(l.mapRead, r.Get())) l.mapRead.push_back(r.Get());
        const char* why = k == fourviews::kBonnet ? BonnetWhy()
                          : l.fwd ? (k == mvrps::kLiveTrack ? (map ? nullptr : kFourNoMap) : shared() ? nullptr : kFourNoRight)
                          : l.tail ? (map || Has(l.g, r.Get()) || (Has(l.mask, r.Get()) && !Has(l.bound, r.Get())) ? nullptr : kFourNoRight)
                          : k != mvrps::kLiveTrack ? kFourSelfRead
                          : map                    ? nullptr
                                                   : kFourNoMap;
        if (!why) continue;
        g_fourAt.Texture(v, ps->slot[k]);
        FourLookNote(why);
        g_fourAt.slot = -1;
        g_fourAt.w = g_fourAt.h = 0;
    }
    if (fourviews::HasLayouts()) {
        ComPtr<ID3D11InputLayout> il;
        c->IAGetInputLayout(&il);
        bool failed = false;
        fourviews::Layout(il.Get(), fourviews::kViews, dev, failed);
        if (failed) FourLookNote(kFourLayout);
    }
    if (g_p.part == PartMvr && g_p.corner && !l.lt && !l.tail && !l.fraction) {
        D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE], a, b;
        UINT n = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        c->RSGetViewports(&n, vp);
        const unsigned odd = g_p.oddViewports;
        if (n) ViewPair(c, "four views, watched", n, vp, a, b);
        if (g_p.oddViewports != odd) FourLookNote("a viewport of another size in the corner layout");
        g_p.oddViewports = odd;
    }
}
// Outer L's live track, G-buffer or forward task begins in a watched frame.
void FourLookStart(bool lt, bool fwd = false) {
    FourState& f = g_four;
    FourLook& l = f.look;
    if (lt) l = FourLook{};
    l.lt = lt;
    l.fwd = fwd;
    if (fwd) {
        l.draws = l.pending = l.blocks = 0;
        l.began = l.fraction = false;
        l.half.clear();
    }
    l.tail = l.late = l.other = l.done = false;
    l.bound.clear();
    l.cams.clear();
    f.draw = 0;
    const Sizes cur = Cur();
    l.w = OuterCloned() ? cur.ow : g_win[0].w;
    l.h = OuterCloned() ? cur.oh : g_win[0].h;
}
// The end of a watched MVR part: the game's targets it drew into become arrays of four slices.
void FourWatchTargets() {
    const Pass& p = g_p;
    if (p.live) {  // multisampled: focus's clones are slices of the game's array, and so are outer R's images
        for (const Copy& cp : g_copies) {
            if (!cp.used || cp.desc.SampleDesc.Count == 1 || cp.tw != p.w || cp.th != p.h || g_four.observe) continue;
            if (cp.native && cp.desc.ArraySize == 4 && !IsScratch(cp.orig)) continue;
            WantFour(cp.orig, false);
            ++g_four.g[GateF].watchArrays;
        }
        return;
    }
    if (p.corner || !g_nativeOn || g_four.observe) return;
    for (const Copy& cp : g_copies) {
        if (!cp.used || cp.tw != p.w || cp.th != p.h || cp.desc.MipLevels != 1) continue;
        if (cp.desc.ArraySize == 4 && IsScratch(cp.orig) == !p.lt) continue;
        WantFour(cp.orig, !p.lt);
        ++g_four.g[GateG].watchArrays;
    }
}
void FourLogShared() {
    FourState& f = g_four;
    if (f.sharedLogged || f.shared.empty()) return;
    f.sharedLogged = true;
    std::string s;
    for (const FourShared& t : f.shared) {
        const D3D11_TEXTURE2D_DESC d = SeenDescOf(t.res);
        char b[96];
        snprintf(b, sizeof(b), "%s%u x %u fmt %d x%u (%s%s%s)", s.empty() ? "" : ", ", d.Width, d.Height, (int)d.Format, d.SampleDesc.Count,
                 t.in & SharedG ? "G" : "", t.in & SharedLit ? "L" : "", t.in & SharedFwd ? "F" : "");
        s += b;
    }
    Log("MVR four views: %zu targets both outers draw into (G-buffer, SSAO and lights, forward), outer R's own copy each: %s", f.shared.size(),
        s.c_str());
}
// Where focus's live track maps come from early runs, both eyes' in outer L's group: they would draw into one map.
bool MapsShared() {
    bool shared = false;
    if (!g_four.observe && (SrScene() || OuterCloned()))
        for (ID3D11Resource* r : g_four.look.mapRead) shared = !ViewTwinReady(r) || shared;
    return shared;
}
void FourWatchEnd(int gate) {
    FourState& f = g_four;
    FourGate& g = f.g[gate];
    if (gate == GateF) FourLogShared();
    f.watching = false;
    g.watchNext = g_frame + 1;
    if (!f.look.draws) {
        g.watchBad = "no draws in outer L's passes";
    } else if (!g.watchBad.empty()) {
        g.watchNext = g_frame + kFourWatchAgain;
    } else if (f.look.pending) {
        g.watchBad = "the patched shaders are being made";
    } else if (gate == GateG && !f.watchedLt) {
        g.watchBad = "no live track pass of outer L";
        g.watchNext = g_frame + kFourWatchAgain;
    } else if (g.watchArrays && ++g.arrayTries < 8) {
        g.watchBad = "the game's targets become four-slice arrays";
        g.watchNext = g_frame + 2;
    } else if (gate == GateG && MapsShared() && ++g.arrayTries < 8) {
        g.watchBad = "focus R's own live track map is being made";
    } else {
        g.ready = !f.observe;
        g.arrayTries = 0;
    }
    if (!f.observe) return;
    if (!g.watchBad.empty())
        FourWhyNot(gate, g.watchBad);
    else if (g.modesOk)
        g.okFrame = g_frame;
}
void FourFrameStart(bool clonesNew) {
    FourState& f = g_four;
    const bool pairs = f.on && !PairsWhy();
    fourviews::MakePairsToo(pairs, OuterCloned() && Cfg().mvrCorner);
    if (f.on && g_enabled && !f.fault) fourviews::MakeAhead(Imm());
    g_pairs.ready = pairs && !g_pairs.pending && g_pairs.hold <= g_frame;
    g_pairs.pending = 0;
    fourviews::CheckFrame(Imm(), f.on && g_enabled);
    // Of the latest forward pass, for that frame's outer R only: kept, they would hold its copies after these are released.
    f.own.clear();
    f.halves.clear();
    f.halfClears.clear();
    f.ownPair[0] = f.ownPair[1] = nullptr;
    if (!f.on) {  // the images kept for outer R go
        for (VelDepth& v : g_velRight)
            if (v.tex) v = VelDepth{};
        if (f.targets.empty() && f.maps.empty() && f.masks.empty() && f.tail.empty()) return;
        f.targets.clear();
        f.maps.clear();
        f.masks.clear();
        f.tail.clear();
        g_cloneViews.clear();
        for (int k = 0; k < (int)g_copies.size(); ++k)
            if (g_copies[k].family) {
                DropViewsOf(k);
                g_copies[k] = Copy{};
            }
        return;
    }
    if (clonesNew) {
        for (FourGate& g : f.g) g.ready = false;
        f.targets.clear();
        f.maps.clear();
        f.masks.clear();
        f.shared.clear();
    }
    f.watching = false;
    f.checkTask = nullptr;
    g_four_rightIn = false;
    f.note = 0;
    f.noteTask = f.fwdTask = nullptr;
    for (FourGate& g : f.g) {
        if (&g == &f.g[GateF] && !f.forward) break;
        g.watch = g_enabled && (f.observe || (!g.ready && g_frame >= g.watchNext && !f.fault && g.hold <= g_frame));
        if (!g.watch) continue;
        g.modesOk = false;
        g.watchArrays = 0;
        g.watchBad.clear();
    }
    f.look = FourLook{};
    f.watchedLt = false;
}
void FourRelease() {
    FourState old = std::move(g_four);
    g_four = FourState{};
    g_four.on = old.on;
    g_four.observe = old.observe;
    g_four.forward = old.forward;
    g_four.st = old.st;
    g_four.tot = old.tot;
    g_four.blocks = std::move(old.blocks);
    g_four.blocksLost = old.blocksLost;
    g_fd = FourDraws{};
    fourviews::Release();
}

bool OtherCopyView(ID3D11View* v);  // below
// From the clears of a pass with several views: every view's slice (or, in the tail, both outers' of a bound mask).
template <class View, class F>
ID3D11View* FourClear(View* v, F&& array) {
    if (g_p.part == PartTail) {
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        for (const TailCopy& t : g_four.tail)
            if (t.bound && t.orig == r.Get()) return t.both.Get();
        return v;
    }
    if (!OuterSize(v) && !(g_p.live && OtherCopyView(v))) return v;  // of another size: the game's own
    ID3D11View* m = array(Imm(), v);
    if (const int k = m ? CopyOfView(m) : -1; k >= 0) {
        g_copies[k].filled = true;
        g_copies[k].pending = false;
    }
    return m ? m : v;
}

// A clear of a mask that has its copy but is not bound now: the copy gets it too (both outers), as a later bind takes the copy
// as it is. The game's own call clears its texture.
void FourTailClear(ID3D11DeviceContext* c, ID3D11RenderTargetView* v, const FLOAT col[4]) {
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    for (const TailCopy& t : g_four.tail) {
        if (!t.used || t.bound || t.orig != r.Get()) continue;
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        v->GetDesc(&d);
        d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray = {0, 0, 2};
        ID3D11View* both = CloneViewOf(t.arr.Get(), 0, &d, sizeof(d));
        if (!both) return PassFailed(g_p, "no view for a clear of a mask");
        Internal in;
        clones::RawScope raw;
        c->ClearRenderTargetView(static_cast<ID3D11RenderTargetView*>(both), col);
        return;
    }
}

// In the live forward passes: the eye's camera constants for the camera check.
// The eye whose window of the camera check comes now, -1: none. Outer R's from its forward pass, or where outer L's drew that,
// from its CForwardRender.
int FourChecks() {
    if (g_four.checkTask) return fourviews::CheckWants(1) ? 1 : -1;
    return t_pass && g_p.live && !g_p.fwdT && !g_p.lt && fourviews::CheckWants(g_p.eye) ? g_p.eye : -1;
}
void FourCameraCheck(ID3D11DeviceContext* c, int eye) {
    if (!g_g.c1) return;
    ID3D11VertexShader* vs = g_fd.gameVs;
    if (!g_p.four) {
        c->VSGetShader(&vs, nullptr, nullptr);
        if (vs) vs->Release();
    }
    if (!fourviews::ReadsCamera(vs)) return;
    ID3D11Buffer* b = nullptr;
    UINT first = 0, num = 0;
    g_g.c1->VSGetConstantBuffers1(fourviews::kCameraSlot, 1, &b, &first, &num);
    if (!b) return;
    Internal in;
    fourviews::CheckWindow(g_g.c1.Get(), eye, b, first, num);
    b->Release();
}

bool FourWatching() { return g_four.watching; }
void FourPassMs(double ms, bool four) {
    for (FourStats* st : {&g_four.st, &g_four.tot}) {
        (four ? st->passMs : st->oldMs) += ms;
        st->oldPasses += !four;
    }
}
// Outer L's live track pass begins: whether the frame's passes draw every view (the reason is noted when not).
bool FourDecides() {
    if (g_four.observe) {
        const char* why = FourModesWhy();
        g_four.g[GateG].modesOk = !why;
        if (why) FourWhyNot(GateG, why);
        return false;
    }
    const char* why = FourWhy();
    if (!why) {
        g_four.want = g_frame;
        return true;
    }
    if (*why) FourWhyNot(GateG, why);
    return false;
}

void OnVs(ID3D11DeviceContext* c, ID3D11VertexShader* vs) {
    Protect("VSSetShader", [&] {
        Pass& p = g_p;
        if (!vs) return;
        if (p.four) {  // FourVs
            ++p.patchedSets;
            return;
        }
        if (p.forward) {  // views per draw (ForwardDraw)
            {
                hookprof::SubScope prof(hookprof::SVsPatched);
                p.vsPatched = mvrvs::IsPatchedRt(vs);
            }
            if (p.vsPatched) {
                ++p.patchedSets;
                FillM(c);
            } else {
                ++p.plainSets;
                char sum[40];
                if (mvrvs::SlotClash(vs, sum)) SlotClash("vertex shader", sum);
            }
            // B20 K4: in the corner layout an unpatched VS draws view 0 at outer's viewport (not while paused at
            // targets of another size, whose viewports stay the game's; the bind that ends the pause sets it).
            if (p.corner && !p.inst && !p.paused && p.vpOuter == p.vsPatched) {
                p.vpOuter = !p.vsPatched;
                SetPassViewport(c, p.vsPatched);
            }
            return;
        }
        const bool shot = g_shot.armed && p.eye == 0;
        char sum[40] = "";
        bool patched;
        {
            hookprof::SubScope prof(hookprof::SVsPatched);
            patched = shot ? mvrvs::IsPatched(vs, sum) : mvrvs::IsPatchedRt(vs);
        }
        NvU32 want = 1;
        if (patched) {
            ++p.patchedSets;
            FillM(c);
            want = 2;
        } else {
            ++p.plainSets;
            char clash[40];
            if (mvrvs::SlotClash(vs, clash)) SlotClash("vertex shader", clash);
            if (shot) {
                auto it = std::find_if(g_shot.plain.begin(), g_shot.plain.end(),
                                       [&](const auto& e) { return e.first == sum; });
                if (it != g_shot.plain.end())
                    ++it->second;
                else if (g_shot.plain.size() < 8)
                    g_shot.plain.push_back({std::string(sum), 1u});
            }
        }
        if (want != p.views && SetViews(c, want)) p.views = want;
        if (p.corner && !p.inst && p.vpOuter == patched) {  // B20 K2: an unpatched VS draws view 0 at outer's viewport
            p.vpOuter = !patched;
            SetPassViewport(c, patched);
        }
    });
}

// The game set VS slot 3 (null when it clears a range): noted as its binding, the module's buffer goes back.
void OnSlot3(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT first, UINT num) {
    Protect("VSSetConstantBuffers", [&] {
        Pass& p = g_p;
        ID3D11Buffer* cb = p.four ? g_fd.vsCb : g_g.rowsCb.Get();
        if (b == cb) return;
        if (b) {
            ++p.cbGame;
            b->AddRef();
        }
        if (p.slot3) p.slot3->Release();
        p.slot3 = b;
        p.slot3First = first;
        p.slot3Num = num;
        ++p.cbRebinds;
        o_vsCb(c, mvrvs::kCbSlot, 1, &cb);
    });
}

void STDMETHODCALLTYPE D_VSSetShader(ID3D11DeviceContext* c, ID3D11VertexShader* vs, ID3D11ClassInstance* const* ci,
                                     UINT n) {
    hookprof::Scope prof(hookprof::KVsShader);
    if (g_p.four && InPass(c)) {
        if (vs && vs == g_fd.vsBound) vs = g_fd.gameVs;  // set again after a read back
        ID3D11VertexShader* use = vs;
        FourGuard("VSSetShader", [&] { use = FourVs(vs); });
        o_vsSet(c, use, nullptr, 0);
        OnVs(c, vs);
        return;
    }
    {
        hookprof::Orig o;
        o_vsSet(c, vs, ci, n);
    }
    if (InPass(c)) OnVs(c, vs);
}
void STDMETHODCALLTYPE D_VSSetCb(ID3D11DeviceContext* c, UINT start, UINT num, ID3D11Buffer* const* b) {
    hookprof::Scope prof(hookprof::KVsCb);
    {
        hookprof::Orig o;
        o_vsCb(c, start, num, b);
    }
    if (!t_pass || t_internal) return;
    const bool hit12 = g_p.four && start <= fourviews::kCameraSlot && start + num > fourviews::kCameraSlot;
    const bool hit3 = start <= mvrvs::kCbSlot && start + num > mvrvs::kCbSlot;
    if ((!hit12 && !hit3) || c != Imm()) return;
    if (hit12) FourCb(0, start, num, b, nullptr, nullptr);
    if (hit3) OnSlot3(c, b ? b[mvrvs::kCbSlot - start] : nullptr, 0, 0);
}
void STDMETHODCALLTYPE D_VSSetCb1(ID3D11DeviceContext1* c, UINT start, UINT num, ID3D11Buffer* const* b,
                                  const UINT* first, const UINT* cnt) {
    hookprof::Scope prof(hookprof::KVsCb);
    {
        hookprof::Orig o;
        o_vsCb1(c, start, num, b, first, cnt);
    }
    if (!t_pass || t_internal) return;
    const bool hit12 = g_p.four && start <= fourviews::kCameraSlot && start + num > fourviews::kCameraSlot;
    const bool hit3 = start <= mvrvs::kCbSlot && start + num > mvrvs::kCbSlot;
    if ((!hit12 && !hit3) || c != Imm()) return;
    if (hit12) FourCb(0, start, num, b, first, cnt);
    if (hit3) {
        const UINT i = mvrvs::kCbSlot - start;
        OnSlot3(c, b ? b[i] : nullptr, first ? first[i] : 0, cnt ? cnt[i] : 0);
    }
}

// O1 step 3: PS slot 3 as bound (NotePsCb), for the MVR draws.
void STDMETHODCALLTYPE D_PSSetCb(ID3D11DeviceContext* c, UINT start, UINT num, ID3D11Buffer* const* b) {
    hookprof::Scope prof(hookprof::KPsCb);
    {
        hookprof::Orig o;
        o_psCb(c, start, num, b);
    }
    if (t_pass && !t_internal && g_p.four && start <= fourviews::kCameraSlot && start + num > fourviews::kCameraSlot &&
        c == Imm())
        FourCb(1, start, num, b, nullptr, nullptr);
    if (start <= mvrps::kCbSlot && start + num > mvrps::kCbSlot) NotePsCb(c, start, num, b);
    clones::OnPsConstantBuffers(c, start, num);
}
void STDMETHODCALLTYPE D_PSSetCb1(ID3D11DeviceContext1* c, UINT start, UINT num, ID3D11Buffer* const* b,
                                  const UINT* first, const UINT* cnt) {
    hookprof::Scope prof(hookprof::KPsCb);
    {
        hookprof::Orig o;
        o_psCb1(c, start, num, b, first, cnt);
    }
    if (t_pass && !t_internal && g_p.four && start <= fourviews::kCameraSlot && start + num > fourviews::kCameraSlot &&
        c == Imm())
        FourCb(1, start, num, b, first, cnt);
    if (start <= mvrps::kCbSlot && start + num > mvrps::kCbSlot) NotePsCb(c, start, num, b);
    clones::OnPsConstantBuffers(c, start, num);
}

// By instancing: the input layout bound now (the hook keeps it from here).
void NoteLayout(ID3D11DeviceContext* c) {
    c->IAGetInputLayout(&g_layout);
    if (g_layout) g_layout->Release();
}
void STDMETHODCALLTYPE D_IASetInputLayout(ID3D11DeviceContext* c, ID3D11InputLayout* il) {
    o_iaLayout(c, il);
    if (c == Imm()) g_layout = il;
}

// By instancing, the draw about to go out in an MVR pass: with two views its instances are doubled, with an input layout
// for it when the layout has per-instance data.
bool InstPass(ID3D11DeviceContext* c) { return t_pass && !t_internal && g_p.inst && c == Imm(); }
template <class F>
void WithTwoViews(ID3D11DeviceContext* c, F&& draw) {
    ++g_p.viewDraws;
    ID3D11InputLayout* const own = g_layout;
    ID3D11InputLayout* const twin = mvrvs::DoubledLayout(own);
    if (twin) {
        ++g_p.twinDraws;
        o_iaLayout(c, twin);
    }
    draw();
    if (twin) o_iaLayout(c, own);
}
// A draw with instances of its own but one view: without the key the patched VS draws them all as view 0.
template <class F>
void WithoutKey(ID3D11DeviceContext* c, F&& draw) {
    ++g_p.keyOffDraws;
    ID3D11Buffer *none = nullptr, *cb = g_g.rowsCb.Get();
    o_vsCb(c, mvrvs::kCbSlot, 1, &none);
    draw();
    o_vsCb(c, mvrvs::kCbSlot, 1, &cb);
}

void STDMETHODCALLTYPE D_DrawIndexedInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, INT e, UINT f) {
    hookprof::Scope prof(hookprof::KDraw);
    // S2.2: sr_cb's instanced draws come through here when both are in (one hook per function).
    if (srcb::Active()) srcb::OnDraw(c);
    if (drawprobe::Armed()) drawprobe::OnDraw(c, _ReturnAddress(), "DrawIndexedInstanced", a, b, d, e);
    if (SkipDraw(c)) return;
    DrawCall call;
    call.kind = DrawCall::DrawIndexedInstanced;
    call.count = a;
    call.instances = b;
    call.start = d;
    call.base = e;
    call.startInstance = f;
    BeforeDraw(c, &call);
    hookprof::Orig orig;
    if (FourPass(c)) return WithFour(c, [&](UINT views) { o_dii(c, a, b * views, d, e, f); });
    if (InstPass(c) && g_p.views == 2) return WithTwoViews(c, [&] { o_dii(c, a, b * 2, d, e, f); });
    if (InstPass(c) && b > 1) return WithoutKey(c, [&] { o_dii(c, a, b, d, e, f); });
    o_dii(c, a, b, d, e, f);
}
void STDMETHODCALLTYPE D_DrawInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, UINT e) {
    hookprof::Scope prof(hookprof::KDraw);
    if (srcb::Active()) srcb::OnDraw(c);  // S2.2
    if (drawprobe::Armed()) drawprobe::OnDraw(c, _ReturnAddress(), "DrawInstanced", a, b);
    if (SkipDraw(c)) return;
    DrawCall call;
    call.kind = DrawCall::DrawInstanced;
    call.count = a;
    call.instances = b;
    call.start = d;
    call.startInstance = e;
    BeforeDraw(c, &call);
    hookprof::Orig orig;
    if (FourPass(c)) return WithFour(c, [&](UINT views) { o_di(c, a, b * views, d, e); });
    if (InstPass(c) && g_p.views == 2) return WithTwoViews(c, [&] { o_di(c, a, b * 2, d, e); });
    if (InstPass(c) && b > 1) return WithoutKey(c, [&] { o_di(c, a, b, d, e); });
    o_di(c, a, b, d, e);
}
void STDMETHODCALLTYPE D_DrawAuto(ID3D11DeviceContext* c) {
    hookprof::Scope prof(hookprof::KDraw);
    if (SkipDraw(c)) return;
    BeforeDraw(c);
    hookprof::Orig orig;
    if (InstPass(c) && g_p.views == 2) ++g_p.lostDraws;
    o_da(c);
}
void STDMETHODCALLTYPE D_DrawIndexedInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) {
    hookprof::Scope prof(hookprof::KDraw);
    if (SkipDraw(c)) return;
    BeforeDraw(c);
    hookprof::Orig orig;
    if (InstPass(c)) {
        if (g_p.views == 2) ++g_p.lostDraws;
        return WithoutKey(c, [&] { o_diii(c, b, o); });
    }
    o_diii(c, b, o);
}
void STDMETHODCALLTYPE D_DrawInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) {
    hookprof::Scope prof(hookprof::KDraw);
    if (SkipDraw(c)) return;
    BeforeDraw(c);
    hookprof::Orig orig;
    if (InstPass(c)) {
        if (g_p.views == 2) ++g_p.lostDraws;
        return WithoutKey(c, [&] { o_dii2(c, b, o); });
    }
    o_dii2(c, b, o);
}

void ReplayDraw(ID3D11DeviceContext* c, const DrawCall& d) {
    switch (d.kind) {
        case DrawCall::Draw: return sunfx::DrawRaw(c, d.count, d.start);
        case DrawCall::DrawIndexed: return sunfx::DrawIndexedRaw(c, d.count, d.start, d.base);
        case DrawCall::DrawInstanced:
            if (o_di)
                o_di(c, d.count, d.instances, d.start, d.startInstance);
            else
                c->DrawInstanced(d.count, d.instances, d.start, d.startInstance);
            return;
        case DrawCall::DrawIndexedInstanced:
            if (o_dii)
                o_dii(c, d.count, d.instances, d.start, d.base, d.startInstance);
            else
                c->DrawIndexedInstanced(d.count, d.instances, d.start, d.base, d.startInstance);
            return;
        default: return;
    }
}

bool CheckVtable(Id vtId, Id execId, const char* name, bool fatal = true) {
    const uintptr_t base = hooks::ExeBase(), vt = hooks::Address(vtId), exec = hooks::Address(execId),
                    finish = hooks::Address(Id::TaskFinish);
    uintptr_t e = 0, f = 0;
    if (vt && exec && finish && hooks::Readable((void*)vt, kVtSlots * 8) &&
        hooks::TryRead((void*)(vt + kExecuteSlot * 8), &e, 8) && hooks::TryRead((void*)(vt + kFinishSlot * 8), &f, 8) &&
        e == exec && f == finish)
        return true;
    Log("MVR G-buffer: %s vtable does not match (Execute at AMS2AVX.exe+0x%llX, Finish +0x%llX; expected +0x%llX, "
        "+0x%llX); %s",
        name, (unsigned long long)(e ? e - base : 0), (unsigned long long)(f ? f - base : 0),
        (unsigned long long)(exec ? exec - base : 0), (unsigned long long)(finish ? finish - base : 0),
        fatal ? "off" : "no early SSAO and lights (mvr_early)");
    return false;
}

}  // namespace

bool Install() {
    if (g_installed) return true;
    Protect("Install", [&] {
        if (!CheckVtable(Id::VtPhase1, Id::Phase1Execute, "CPhase1Render") ||
            !CheckVtable(Id::VtBuild, Id::BuildExecute, "CPhase1BuildCommandThread"))
            return;
        g_phase1Vt = hooks::Address(Id::VtPhase1);
        g_buildVt = hooks::Address(Id::VtBuild);
        if (CheckVtable(Id::VtSsao, Id::SsaoExecute, "CSSAORender", false) &&
            CheckVtable(Id::VtPhase2, Id::Phase2Execute, "CPhase2Render", false) &&
            CheckVtable(Id::VtPhase3, Id::Phase3Execute, "CPhase3Render", false)) {
            g_ssaoVt = hooks::Address(Id::VtSsao);
            g_phase2Vt = hooks::Address(Id::VtPhase2);
            g_phase3Vt = hooks::Address(Id::VtPhase3);
        }
        g_early = Cfg().mvrEarly;
        g_forwardOn = Cfg().mvrForward && g_phase3Vt;
        SetForwardDepth(Cfg().mvrForwardDepth);
        g_velSkipOn = Cfg().mvrVelocitySkip;
        g_gbufPsOn = Cfg().mvrGbufferPs;
        g_directOn = Cfg().mvrDirectExtract;
        g_nativeOn = Cfg().mvrNativeTargets;
        g_msColorSkip = Cfg().mvrMsColorSkip;
        g_msSlices = Cfg().mvrMsSlices;
        g_gbufSlices = Cfg().mvrGbufferSlices;
        g_fwdOther = Cfg().mvrForwardOther;
        g_gbufWithFwd = Cfg().mvrGbufferWithForward;
        g_ltOn = Cfg().mvrLiveTrackSkip;
        g_ltEarlyOn = Cfg().mvrLiveTrackEarly;
        SetLiveTrackMvr(Cfg().mvrLiveTrackMvr);
        SetForwardTransparent(Cfg().mvrForwardTransparent);
        SetForwardTransparentLate(Cfg().mvrForwardTransparentLate);
        g_installed = true;
        Log("MVR G-buffer: on; outer L's and outer R's G-buffer pass draw the eye's focus too (MVR, view 1 in the "
            "corner of slice 1 of two-slice copies), the focus groups skip CPhase1BuildCommandThread and CPhase1Render "
            "and get it in their clones; jitter fix %s; hotkey 0x%X+0x%X; early SSAO and lights of focus L (mvr_early) "
            "%s, hotkey 0x%X+0x%X; forward test in shots (mvr_forward_test) %s; live forward of both eyes "
            "(mvr_forward) %s, hotkey 0x%X+0x%X, its depth %s (hotkey 0x%X+0x%X)",
            Cfg().mvrJitterFix ? "on" : "off", Cfg().mvrKeyMod, Cfg().mvrKey,
            !g_ssaoVt ? "unavailable" : EarlyName(g_early), Cfg().mvrKeyMod, Cfg().mvrEarlyKey,
            !g_phase3Vt ? "unavailable" : Cfg().mvrForwardTest ? "on" : "off",
            !g_phase3Vt ? "unavailable" : g_forwardOn ? "on" : "off", Cfg().mvrKeyMod, Cfg().mvrForwardKey,
            ForwardDepthName(g_fwdDepth), Cfg().mvrKeyMod, Cfg().mvrForwardDepthKey);
    });
    g_on = g_installed;
    return g_installed;
}

static bool g_instHooks = false;  // S2.2: DrawIndexedInstanced and DrawInstanced hooked here (sr_cb's go through them)
static std::atomic<bool> g_instanced{false};  // the device draws the second view by instancing

void InstallD3DHooks(ID3D11DeviceContext* imm) {
    if (!g_installed || g_d3dHooked || !imm) return;
    g_d3dHooked = true;
    Protect("InstallD3DHooks", [&] {
        // ID3D11DeviceContext vtable slots (d3d11.h order); VSSetConstantBuffers1 is ID3D11DeviceContext1's 119,
        // PSSetConstantBuffers1 its 123.
        const bool a = ctxhooks::Create(imm, 11, (void*)D_VSSetShader, (void**)&o_vsSet, "VSSetShader");
        const bool b = ctxhooks::Create(imm, 7, (void*)D_VSSetCb, (void**)&o_vsCb, "VSSetConstantBuffers");
        const bool p = ctxhooks::Create(imm, 16, (void*)D_PSSetCb, (void**)&o_psCb, "PSSetConstantBuffers");
        bool b1 = false, p1 = false;
        ComPtr<ID3D11DeviceContext1> c1;
        if (SUCCEEDED(imm->QueryInterface(IID_PPV_ARGS(&c1)))) {
            b1 = ctxhooks::Create(c1.Get(), 119, (void*)D_VSSetCb1, (void**)&o_vsCb1,
                                 "VSSetConstantBuffers1");
            p1 = ctxhooks::Create(c1.Get(), 123, (void*)D_PSSetCb1, (void**)&o_psCb1,
                                 "PSSetConstantBuffers1");
        }
        g_cbTracked = p && (!c1 || p1);  // else PS slot 3 is read back at each MVR draw
        const bool d = ctxhooks::Create(imm, 20, (void*)D_DrawIndexedInstanced, (void**)&o_dii, "DrawIndexedInstanced");
        const bool e = ctxhooks::Create(imm, 21, (void*)D_DrawInstanced, (void**)&o_di, "DrawInstanced");
        g_instHooks = d && e;
        g_drawHooks = a && b && d && e && (!c1 || b1);
        const bool f = ctxhooks::Create(imm, 38, (void*)D_DrawAuto, (void**)&o_da, "DrawAuto");
        const bool g = ctxhooks::Create(imm, 39, (void*)D_DrawIndexedInstancedIndirect, (void**)&o_diii,
                                       "DrawIndexedInstancedIndirect");
        const bool h = ctxhooks::Create(imm, 40, (void*)D_DrawInstancedIndirect, (void**)&o_dii2,
                                       "DrawInstancedIndirect");
        Log("MVR G-buffer: D3D11 hooks: VSSetShader %s, VSSetConstantBuffers %s, VSSetConstantBuffers1 %s, draws (shot "
            "counts) %s, PSSetConstantBuffers %s, PSSetConstantBuffers1 %s",
            a ? "ok" : "FAILED", b ? "ok" : "FAILED", b1 ? "ok" : c1 ? "FAILED" : "(no ID3D11DeviceContext1)",
            d && e && f && g && h ? "ok" : "FAILED", p ? "ok" : "FAILED", p1 ? "ok" : c1 ? "FAILED" : "(none)");
        ComPtr<ID3D11Device> dev;
        imm->GetDevice(&dev);
        const mvrvs::Api api = mvrvs::DeviceApi(dev.Get());
        g_instanced = api == mvrvs::Api::Instanced;
        if (api == mvrvs::Api::None) {
            g_on = false;
            Log("MVR G-buffer: off (the graphics card cannot draw a second view)");
        }
        const bool il = ctxhooks::Create(imm, 17, (void*)D_IASetInputLayout, (void**)&o_iaLayout, "IASetInputLayout");
        if (api == mvrvs::Api::Instanced && (!il || !d || !e || !f || !g || !h)) {
            g_on = false;
            Log("MVR G-buffer: off (a draw hook is missing: a draw could keep its own instance count)");
        }
        if (!a || !b || (c1 && !b1)) {
            g_on = false;
            Log("MVR G-buffer: off (a VS hook is missing: MVR could reach a VS without view 1, or slot 3 a game "
                "buffer)");
        }
        diag::Set(diag::kMvrKey, api == mvrvs::Api::None ? diag::kMvrUnsupported
                                 : !g_on                 ? "off: a D3D11 hook is missing"
                                 : api == mvrvs::Api::Nvapi ? "on, NVIDIA Multi-View Rendering"
                                                            : "on, by instancing");
    });
}

void SetJitterSource(JitterFn fn) { g_jitterFn = fn; }

bool On() { return g_on.load(std::memory_order_relaxed); }
bool SlotOff() { return g_slotOff; }

bool InstancedDrawHooks() { return g_instHooks; }

bool Instanced() { return g_instanced.load(std::memory_order_relaxed); }

void OnFrameStart(bool enabled) {
    if (!g_installed) return;
    g_keep = FwdKeep{};
    Protect("OnFrameStart", [&] {
        const uint32_t gen = gpu::Generation();
        if (gen != g_gen && !g_testCtx) {
            g_gen = gen;
            ReleaseAll();
        }
        ++g_frame;
        if (g_ltCmp.shotFrame && g_ltCmp.shotFrame < g_frame) {  // mode 2's shot: the grabs are a frame old
            g_ltCmp.shotFrame = 0;
            if (shots::Active()) shots::End(Imm());
        }
        if (g_p.part != PartNone) {  // a pass whose task did not end
            t_pass = false;
            ReleasePassRefs(g_p);
            g_p = Pass{};
        }
        bool clonesNew = false;
        // Clones made again (B17's arrays, a list change): the module's views on the old ones go (they hold them).
        if (const uint32_t cg = clones::Generation(); cg != g_cloneGen) {
            g_cloneGen = cg;
            g_cloneViews.clear();
            g_srvClones.clear();
            // B20 K5b: a copy may now draw into an engine array (or no more): made again at the next bind
            g_views.clear();
            for (Copy& cp : g_copies) cp = Copy{};
            clonesNew = true;
        }
        if (g_cloneViews.size() >= kCloneViewsMax) g_cloneViews.clear();
        TrimLtViews(clonesNew);
        // Copies not used for a while (B17: the game's targets became arrays, or the other mode) are released.
        for (int k = 0; k < (int)g_copies.size(); ++k)
            if (g_copies[k].arr && g_copies[k].lastFrame + 120 < g_frame) {
                DropViewsOf(k);
                g_copies[k] = Copy{};
            }
        if (g_shot.armed) {
            ReportShot();
            g_shot = Shot{};
        }
        if (g_fshot.armed) {
            ReportForward();
            g_fshot = FwdShot{};
        }
        t_fwdFocusTask = nullptr;
        g_probe = Probe{};
        g_curFocus = -1;
        g_velBound.store(-1, std::memory_order_relaxed);
        g_ltWatch.store(-1, std::memory_order_relaxed);
        const bool on = enabled && On() && !g_slotOff;
        if (on != g_enabled)
            Log("MVR G-buffer: %s (frame %llu)", on ? "ON" : "OFF (the focus groups run their own pass)",
                (unsigned long long)g_frame);
        g_enabled = on;
        for (FocusState& f : g_focus)
            f.decided = f.skip = f.early = f.earlyLights = f.ssaoAgain = f.refill = f.gbufSeen = false;
        FourFrameStart(clonesNew);
        ++g_st.frames;
        ++g_tot.frames;
    });
}

int PrepareShot(const char** names, int base, int max, shots::Pair* pairs, int maxPairs, int* pairCount) {
    *pairCount = 0;
    if (!On()) return 0;
    int n = 0;
    Protect("PrepareShot", [&] {
        if (!g_enabled) {
            Log("MVR G-buffer: no comparison in this shot (off by the hotkey)");
            return;
        }
        if (Cfg().mvrForwardTest && g_early) {
            const char* why = g_early != 1      ? "it needs mvr_early=1 (focus L's SSAO and lights in outer L's group)"
                              : !mvrps::On()    ? "it needs [debug] mvr_ps_patch=1"
                              : !g_phase3Vt     ? "the CPhase3Render vtable did not match"
                              : max < 2 * kMaxTargets || maxPairs < kMaxTargets ? "no room for its images"
                                                                               : nullptr;
            if (why) {
                Log("MVR forward test: no comparison in this shot (%s)", why);
                return;
            }
            FwdShot& sh = g_fshot;
            sh = FwdShot{};
            sh.armed = true;
            sh.base = base;
            sh.frame = g_frame;
            for (int k = 0; k < kMaxTargets; ++k) {
                snprintf(g_fwdNames[2 * k], sizeof(g_fwdNames[0]), "mvr_f%d_focus", k);
                snprintf(g_fwdNames[2 * k + 1], sizeof(g_fwdNames[0]), "mvr_f%d_ours", k);
                names[base + 2 * k] = g_fwdNames[2 * k];
                names[base + 2 * k + 1] = g_fwdNames[2 * k + 1];
                snprintf(g_fwdLabels[k], sizeof(g_fwdLabels[k]), "MVR forward %d: focus L vs view 1 of outer L", k);
                pairs[k] = {base + 2 * k, base + 2 * k + 1, g_fwdLabels[k]};
            }
            *pairCount = kMaxTargets;
            n = 2 * kMaxTargets;
            Log("MVR forward test: armed in frame %llu (outer L's CPhase3Render with MVR, focus L's own for the "
                "comparison)",
                (unsigned long long)g_frame);
            return;
        }
        if (!Cfg().mvrShotCompare) {
            Log("MVR G-buffer: no comparison in this shot (mvr_shot_compare=0: the shot shows the frame as it runs)");
            // B20 K5a diagnosis: outer L's multisampled forward color slices as its live pass left them (resolved).
            if (g_forwardOn && max >= kSliceShots) {
                g_sliceShot = SliceShot{};
                g_sliceShot.armed = true;
                g_sliceShot.base = base;
                g_sliceShot.frame = g_frame;
                for (int k = 0; k < kSliceShots; ++k) {
                    snprintf(g_sliceShotNames[k], sizeof(g_sliceShotNames[k]), "mvr_fwd_l_slice%d", k);
                    names[base + k] = g_sliceShotNames[k];
                }
                n = kSliceShots;
            }
            return;
        }
        if (g_early) {  // the comparison needs focus's own G-buffer pass, the early tasks need it skipped
            Log("MVR G-buffer: no comparison in this shot (mvr_early %s: the shot shows the early tasks)",
                EarlyName(g_early));
            return;
        }
        if (max < kShotImages || maxPairs < kMaxTargets + kMaxMasks) {
            Log("MVR G-buffer: no comparison in this shot (no room for its images)");
            return;
        }
        Shot& sh = g_shot;
        sh = Shot{};
        sh.armed = true;
        sh.base = base;
        sh.frame = g_frame;
        for (int k = 0; k < kMaxTargets + kMaxMasks; ++k) {
            const bool mask = k >= kMaxTargets;
            const int j = mask ? k - kMaxTargets : k;
            snprintf(g_shotNames[2 * k], sizeof(g_shotNames[0]), "mvr_%s%d_focus", mask ? "m" : "g", j);
            snprintf(g_shotNames[2 * k + 1], sizeof(g_shotNames[0]), "mvr_%s%d_ours", mask ? "m" : "g", j);
            names[base + 2 * k] = g_shotNames[2 * k];
            names[base + 2 * k + 1] = g_shotNames[2 * k + 1];
            snprintf(g_shotLabels[k], sizeof(g_shotLabels[k]), "MVR %s %d: focus L vs %s", mask ? "mask" : "G-buffer", j,
                     mask ? "outer L's in the window" : "from outer L");
            pairs[k] = {base + 2 * k, base + 2 * k + 1, g_shotLabels[k]};
        }
        *pairCount = kMaxTargets + kMaxMasks;
        n = kShotImages;
    });
    return n;
}

void CancelShot() {
    if (g_shot.armed) Protect("CancelShot", [&] { g_shot = Shot{}; });
    if (g_fshot.armed) Protect("CancelShot", [&] { g_fshot = FwdShot{}; });
}

void SetNearPlane(float metres) { g_nearPlane = metres > 0 && metres < 10 ? metres : 0; }
void SetWindow(int eye, bool valid, double sx, double ox, double sy, double oy, uint32_t width, uint32_t height) {
    if (eye < 0 || eye > 1) return;
    Win& w = g_win[eye];
    if (w.frame != g_frame) g_winPrev[eye] = w;
    w.valid = valid;
    w.frame = g_frame;
    w.sx = sx;
    w.ox = ox;
    w.sy = sy;
    w.oy = oy;
    w.w = width;
    w.h = height;
}

bool MotionWindows(int eye, double cur[4], double prev[4], bool* fromOuter) {
    if (eye < 0 || eye > 1 || !On()) return false;
    const Win& w = g_win[eye];
    if (!w.valid || w.frame != g_frame) return false;
    const Win& p = g_winPrev[eye].valid && g_winPrev[eye].frame + 1 == g_frame ? g_winPrev[eye] : w;
    const double c[4] = {w.sx, w.ox, w.sy, w.oy}, q[4] = {p.sx, p.ox, p.sy, p.oy};
    memcpy(cur, c, sizeof(c));
    memcpy(prev, q, sizeof(q));
    *fromOuter = g_fwdSkipFrame[eye] == g_frame;
    return true;
}

void SetMode(Mode m) { g_mode = m; }
Mode GetMode() { return g_mode; }
const char* ModeName(Mode m) {
    switch (m) {
    case Mode::Skip:
        return "SKIP (normal B8: focus skips its pass and gets outer's, the depth made conservative by mvr_depth_dilate, "
               "mvr_depth_slope, mvr_depth_bias)";
    case Mode::SkipRaw: return "SKIP RAW (focus gets outer's with the depth as MVR drew it: flickers)";
    case Mode::NoDepth: return "NO DEPTH (focus runs its own pass, then outer's on top except the depth)";
    case Mode::OuterOnly: return "OUTER ONLY (outer's pass with MVR, focus runs its own and gets nothing)";
    case Mode::Overwrite: return "OVERWRITE (focus runs its own pass, then all of outer's on top)";
    }
    return "?";
}

void FocusGroup(int eye, bool projected) {
    if (eye < 0 || eye > 1) return;
    g_focus[eye].projected = projected;
    g_focus[eye].frame = g_frame;
}

void SetForward(bool on) { g_forwardOn = on; }
bool GetForward() { return g_forwardOn; }
void SetForwardDepth(int mode) { g_fwdDepth = mode >= 0 && mode < kForwardDepthModes ? mode : 3; }
int GetForwardDepth() { return g_fwdDepth; }
const char* ForwardDepthName(int mode) {
    switch (mode) {
    case 0: return "AS DRAWN (view 1's depth as MVR drew it)";
    case 1: return "BIAS (plus mvr_depth_bias float steps)";
    case 2: return "STASH (conservative like the G-buffer stash: dilate, slope, bias)";
    case 3: return "AS DRAWN + VELOCITY (as drawn; focus's velocity pass on a conservative copy)";
    }
    return "?";
}
void SetMsColorSkip(bool on) { g_msColorSkip = on; }
bool GetMsColorSkip() { return g_msColorSkip; }
void SetPhase3BuildVtable(uintptr_t vt) { g_phase3BuildVt = vt; }

void FocusGroupIn(int eye) {
    g_keep = FwdKeep{};
    g_ltWatch.store(-1, std::memory_order_relaxed);
    if (!On() || eye < 0 || eye > 1) return;
    g_curFocus = eye;
}

void EyeGroupEnd() {
    g_ltWatch.store(-1, std::memory_order_relaxed);
    g_keep = FwdKeep{};
}

void SetLiveTrackVtables(uintptr_t render, uintptr_t build) {
    if (render == g_ltRenderVt && build == g_ltBuildVt) return;
    g_ltRenderVt = render;
    g_ltBuildVt = render ? build : 0;
    if (!g_installed) return;
    if (render)
        Log("MVR live track: focus's CLiveTrackRender found (vtable AMS2AVX.exe+0x%llX, its build %s); skipped with "
            "the G-buffer and forward from outer: %s",
            (unsigned long long)(render - hooks::ExeBase()), build ? "found" : "NOT FOUND", g_ltOn ? "on" : "off");
    else
        Log("MVR live track: no CLiveTrackRender in the focus groups; focus draws its own map");
}
void SetLiveTrackSkip(bool on) {
    if (on) g_ltStopped = false;
    g_ltOn = on;
}
bool GetLiveTrackSkip() { return g_ltOn; }
void SetTaskMapFrame(bool on) {
    g_ltMapFrame = on;
    g_s1Frame = on;
    g_s1Color = g_s1Depth = nullptr;
    g_s1Sizes.clear();
    g_s1Loose = 0;
    if (on) S1Protect("frame", [&] { Log("MVR task map S1 (frame %llu): engine sizes %s", (unsigned long long)g_frame,
                                         EngineSizesText().c_str()); });
}

bool TaskMapOn() { return g_map.on && g_s1Frame.load(std::memory_order_relaxed); }
bool TaskMapFrame() { return g_s1Frame.load(std::memory_order_relaxed); }

void TaskMapEvent(const char* text) {
    if (!g_s1Frame.load(std::memory_order_relaxed)) return;
    S1Protect("event", [&] {
        if (g_map.on && g_map.tid == GetCurrentThreadId()) {
            if (g_map.events.size() > 1500) {
                g_map.eventsMore = true;
                return;
            }
            char b[48];
            snprintf(b, sizeof(b), "%s[at draw %u] ", g_map.events.empty() ? "" : ", ", g_map.draws);
            g_map.events += b;
            g_map.events += text;
            return;
        }
        if (g_s1Loose.fetch_add(1) < 48)
            Log("MVR task map S1 (frame %llu): outside a mapped task (thread %lu%s): %s", (unsigned long long)g_frame,
                GetCurrentThreadId(), g_map.on ? ", a task is mapped on another thread" : "", text);
    });
}

// The TAA resolve's draw by what is bound (as dlaa.cpp IsTaaResolve): target and t2 history R11G11B10_FLOAT, t3
// motion vectors R16G16_FLOAT, t5 locks R8_UNORM.
void TaskMapDraw6(ID3D11DeviceContext* c, void* caller) {
    if (t_internal || c != Imm()) return;
    S1Protect("draw", [&] {
        ID3D11ShaderResourceView* srv[6] = {};
        c->PSGetShaderResources(0, 6, srv);
        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11DepthStencilView* dsv = nullptr;
        c->OMGetRenderTargets(1, &rtv, &dsv);
        auto fmt = [](ID3D11ShaderResourceView* v) {
            if (!v) return DXGI_FORMAT_UNKNOWN;
            D3D11_SHADER_RESOURCE_VIEW_DESC d;
            v->GetDesc(&d);
            return d.Format;
        };
        bool taa = false;
        if (rtv && srv[0] && srv[1] && srv[3]) {
            D3D11_RENDER_TARGET_VIEW_DESC rd;
            rtv->GetDesc(&rd);
            taa = rd.Format == DXGI_FORMAT_R11G11B10_FLOAT && fmt(srv[2]) == DXGI_FORMAT_R11G11B10_FLOAT &&
                  fmt(srv[3]) == DXGI_FORMAT_R16G16_FLOAT && fmt(srv[5]) == DXGI_FORMAT_R8_UNORM;
        }
        if (taa) {
            g_s1Color = OriginalOf(srv[1]);
            g_s1Depth = OriginalOf(srv[0]);
            bool ok = false;
            ComPtr<ID3D11Resource> col;
            srv[1]->GetResource(&col);
            const D3D11_TEXTURE2D_DESC d = DescOf(col.Get(), &ok);
            char b[320];
            snprintf(b, sizeof(b),
                     "TAA resolve draw (target %s, color source %s %ux%u, linear depth %s, history %s, velocity %s, "
                     "depth target %s) from %s",
                     ResId(OriginalOf(rtv)).c_str(), ResId(g_s1Color).c_str(), ok ? d.Width : 0, ok ? d.Height : 0,
                     ResId(g_s1Depth).c_str(), ResId(OriginalOf(srv[2])).c_str(), ResId(OriginalOf(srv[3])).c_str(),
                     dsv ? ResId(OriginalOf(dsv)).c_str() : "none", CodeAt(caller).c_str());
            TaskMapEvent(b);
        }
        for (auto* v : srv)
            if (v) v->Release();
        if (rtv) rtv->Release();
        if (dsv) dsv->Release();
    });
}

void TaskMapViewports(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* vps, void* caller) {
    if (!g_map.on || g_map.tid != GetCurrentThreadId() || t_internal || c != Imm() || !n || !vps) return;
    S1Protect("viewports", [&] {
        for (TaskMap::Vp& v : g_map.vps) {
            if (v.w == vps[0].Width && v.h == vps[0].Height && v.caller == caller) {
                ++v.n;
                return;
            }
        }
        if (g_map.vps.size() >= 8) {
            g_map.vpMore = true;
            return;
        }
        g_map.vps.push_back({vps[0].Width, vps[0].Height, caller, 1});
    });
}

Kind KindOf(uint8_t* task) {
    uintptr_t vt = 0;
    if (!g_installed || !task || !hooks::TryRead(task, &vt, 8) || !vt) return Kind::Other;
    if (vt == g_phase1Vt) return Kind::Phase1;
    if (vt == g_buildVt) return Kind::Build;
    if (vt == g_ssaoVt) return Kind::Ssao;
    if (vt == g_phase2Vt) return Kind::Phase2;
    if (vt == g_phase3Vt) return Kind::Phase3;
    return Kind::Other;
}

void SetEarly(int mode) { g_early = mode >= 0 && mode < kEarlyModes ? mode : 0; }
int GetEarly() { return g_early; }
const char* EarlyName(int mode) {
    switch (mode) {
    case 1: return "SSAO and lights";
    case 2: return "SSAO only";
    case 3: return "DIAGNOSIS swap and CBeginEye only (no task moved)";
    case 4: return "DIAGNOSIS SSAO early and again in the focus group";
    case 5: return "DIAGNOSIS SSAO early, the G-buffer filled again in the focus group";
    }
    return "off";
}

void EarlyRefused(int eye, const char* why) {
    if (eye < 0 || eye > 1 || !why) return;
    g_test.earlyWhy = why;  // static text
    AddReason(g_st.earlyReasons, why);
    AddReason(g_tot.earlyReasons, why);
}

// B20 K4: focus at the game's size has the identity focus set (clones::SetFocusIdentity): the engine's texture behind
// focus R's first stashed target is a focus clone of its own, so it gets focus R's twin. The smoke's fake clones: yes.
bool IdentitySet() {
    if (g_cloneFn || g_focusOwn) return true;
    const Stash& s = g_stash[1];
    ID3D11Resource* e = s.n ? EngineOf(s.g[0].orig) : nullptr;
    return e && clones::IsClone(e);
}

bool EarlyWanted(int eye) {
    // Focus L; focus R only with the live forward pass (B9d), into focus R's own clones (mvr_pass.h).
    if (!On() || !g_early || !g_enabled || eye < 0 || eye > 1) return false;
    if (eye == 1 && !(g_forwardOn && g_early == 1)) return false;
    if (!g_ssaoVt || !g_phase2Vt || !g_phase3Vt) return false;      // logged at the start
    if (g_earlyOk[eye] == g_frame) return false;  // focus R's: it ran in outer L's group (the four views)
    const char* why = nullptr;
    if (g_mode != Mode::Skip)
        why = "a diagnosis mode of the G-buffer is on";
    else if (g_shot.armed)
        why = "shot frame";
    else if (!g_stash[eye].valid || g_stash[eye].frame != g_frame)
        why = "no stash from outer's pass in this frame";
    // B20 K3: focus L also in the corner layout and with DLSS SR's scene sets (the run puts focus's targets in: its
    // clones, scene clones or the engine's textures). B20 K4: focus R's too, into the twins of those targets (of the
    // scene clones with DLSS SR; focus at the game's size needs the identity focus set for them, SetSizes).
    else if (eye == 1 && g_stash[eye].corner && FocusAtGame() && !IdentitySet())
        why = "focus R at the game's size without its own targets (mvr_forward and mvr_corner at the session start)";
    else if (g_focus[eye].decided)
        why = "the focus group already decided";
    else if (eye == 1 && !TwinsReady())
        why = "focus R's own clones are not made yet";
    if (why) EarlyRefused(eye, why);
    return why == nullptr;
}

bool EarlyBegin(int eye, bool projected) {
    if (eye < 0 || eye > 1) return false;
    bool ok = false;
    Protect("EarlyBegin", [&] {
        FocusGroup(eye, projected);
        if (const char* why = Decide(eye)) {
            EarlyRefused(eye, why);
            return;
        }
        FocusState& f = g_focus[eye];
        f.decided = f.skip = f.early = true;
        f.earlyLights = g_early == 1;
        f.ssaoAgain = g_early == 4;
        f.refill = g_early == 5;
        if (g_lastSkip[eye] == 0) {
            ++g_st.switches[eye];
            ++g_tot.switches[eye];
        }
        g_lastSkip[eye] = 1;
        // The clones the early tasks write: each gets focus R's twin (B20 K4: also in the corner layout and with DLSS
        // SR's scene clones).
        g_track = g_forwardOn;
        Fill(Imm(), eye);
        ok = true;
    });
    return ok;
}

void EarlyWaited(double ms) {
    for (Stats* s : {&g_st, &g_tot}) {
        ++s->earlyWaits;
        if (ms > 0.001) ++s->earlyWaited;
        s->earlyWaitMs += ms;
        s->earlyWaitMax = std::max(s->earlyWaitMax, ms);
    }
}

void EarlyEnd(int eye, double ms, bool ok) {
    g_track = false;
    if (eye < 0 || eye > 1) return;
    ++g_st.earlyRuns[eye];
    ++g_tot.earlyRuns[eye];
    g_st.earlyMs[eye] += ms;
    g_tot.earlyMs[eye] += ms;
    if (ok && g_focus[eye].early && g_focus[eye].earlyLights) g_earlyOk[eye] = g_frame;
    if (!ok) {
        ++g_st.earlyFaults;
        ++g_tot.earlyFaults;
    }
}

void TaskMapBegin(const char* group, const char* name, bool detail) {
    g_map = TaskMap{};
    g_map.on = true;
    g_map.detail = detail;
    snprintf(g_map.group, sizeof(g_map.group), "%s", group ? group : "?");
    snprintf(g_map.name, sizeof(g_map.name), "%s", name ? name : "?");
    g_map.tid = GetCurrentThreadId();
    g_map.fwd = detail && !strcmp(g_map.name, "CForwardRender");
    if (g_s1Frame.load(std::memory_order_relaxed))
        S1Protect("task begin", [&] { g_map.sizesBegin = EngineSizesText(); });
}

// The S1 line of a mapped task (TaskMapEnd): only when it saw something S1 is after.
void TaskMapS1Line() {
    std::string sizesEnd = EngineSizesText();
    std::string s;
    if (!g_map.events.empty()) s += "; events: " + g_map.events + (g_map.eventsMore ? " ..." : "");
    if (g_map.postColor) {
        s += "; draws into the TAA color source after its draw " + std::to_string(g_map.postColor) + " (depth target " +
             (g_map.postDsv ? ResId(g_map.postDsv) : std::string("none")) + (g_map.postDsvMixed ? ", others too" : "") +
             ")";
    }
    if (!g_map.vps.empty()) {
        s += "; viewports:";
        for (const TaskMap::Vp& v : g_map.vps) {
            char b[160];
            snprintf(b, sizeof(b), " %gx%g from %s x%u", v.w, v.h, CodeAt(v.caller).c_str(), v.n);
            s += b;
        }
        if (g_map.vpMore) s += " ...";
    }
    if (g_map.sizesBegin != g_s1Sizes) s += "; engine sizes at the start: " + g_map.sizesBegin;
    if (sizesEnd != g_map.sizesBegin) s += "; engine sizes at the end: " + sizesEnd;
    g_s1Sizes = sizesEnd;
    if (s.empty()) return;
    Log("MVR task map S1 (frame %llu): %s %s (draws %u)%s", (unsigned long long)g_frame, g_map.group, g_map.name,
        g_map.draws, s.c_str());
}

void TaskMapEnd() {
    if (!g_map.on) return;
    g_map.on = false;
    if (g_s1Frame.load(std::memory_order_relaxed)) S1Protect("task end", [&] { TaskMapS1Line(); });
    if (!g_map.draws && !g_map.binds && !g_map.clears) return;
    std::string det;
    if (g_map.detail) {
        auto list = [](std::vector<std::pair<UINT, void*>>& v, const char* pre, bool desc) {
            std::sort(v.begin(), v.end());
            std::string out;
            for (const auto& [slot, r] : v) {
                char b[96];
                std::string d;
                if (desc) {
                    bool ok = false;
                    const D3D11_TEXTURE2D_DESC td = DescOf((ID3D11Resource*)r, &ok);
                    if (ok) d = " " + std::to_string(td.Width) + "x" + std::to_string(td.Height) + " f" +
                                std::to_string((int)td.Format);
                }
                snprintf(b, sizeof(b), "%s%s%u%s %s", out.empty() ? "" : ", ", pre, slot, d.c_str(), ResId(r).c_str());
                out += b;
            }
            return out;
        };
        det = "; PS srv: " + list(g_map.srvs, "t", true) + (g_map.srvMore ? ", more" : "") + "; PS cb: " +
              list(g_map.cbs, "b", false);
    }
    Log("MVR task map (frame %llu): %s %s: draws %u, binds %u, clears %u; targets: %s%s%s", (unsigned long long)g_frame,
        g_map.group, g_map.name, g_map.draws, g_map.binds, g_map.clears,
        g_map.targets.empty() ? "none" : g_map.targets.c_str(), g_map.more ? ", more" : "", det.c_str());
    for (size_t i = 0; i < g_map.segs.size(); ++i) {
        const TaskMap::Seg& s = g_map.segs[i];
        if (!s.draws) continue;
        Log("MVR forward map (frame %llu): %s %s bind %zu at draw %u: %s; draws %u: PS patched %u, not needed %u, "
            "original %u, unknown %u; VS without the patch %u; self-reads %u; target-size PS textures outside the patch "
            "%u (%s)",
            (unsigned long long)g_frame, g_map.group, g_map.name, i, s.first, s.targets.c_str(), s.draws, s.ps[1],
            s.ps[2], s.ps[3], s.ps[0], s.vsPlain, s.selfReads, s.screenOther, s.tex.empty() ? "none" : s.tex.c_str());
    }
    if (g_map.segMore) Log("MVR forward map: %s %s: more than 64 binds", g_map.group, g_map.name);
}

// Forward test (B9c): outer L's CPhase3Render starts the MVR pass, focus L's is noted for the comparison after it.
void ForwardTask(uint8_t* task, int group) {
    FwdShot& sh = g_fshot;
    if (group == kFocusL) {
        if (sh.outerDone && !sh.focusDone) t_fwdFocusTask = task;
        return;
    }
    if (group != kOuterL || sh.outerDone) return;
    const char* why = !g_enabled                    ? "MVR G-buffer off (hotkey)"
                      : g_mode != Mode::Skip        ? "a diagnosis mode of the G-buffer is on"
                      : g_earlyOk[0] != g_frame     ? "focus L's SSAO and lights did not run early in this frame"
                      : g_p.part != PartNone        ? "another MVR pass is running"
                      : !mvrps::On()                ? "the PS patch is off"
                                                    : nullptr;
    if (why) return FwdRefused(why);
    PassBegin(task, kOuterL, true);
}

// B9d: why outer's live forward pass does not run now (null: it runs; "": off, nothing counted).
const char* LiveWanted(int e) {
    if (!g_forwardOn) return "";
    if (g_liveFaultOff) return "off after faults at the end of outer's pass";
    if (!g_enabled) return "MVR G-buffer off (hotkey)";
    if (g_mode != Mode::Skip) return "a diagnosis mode of the G-buffer is on";
    // B20 K4: also with DLSS SR's scene sets and in the corner layout (B20 K5: a multisampled one on outer slice arrays).
    if (g_earlyOk[e] != g_frame) return "focus's SSAO and lights did not run early in this frame";
    if (g_p.part != PartNone) return "another MVR pass is running";
    if (!mvrps::On()) return "the PS patch is off";
    return nullptr;
}

// O3: why outer's CForwardRender of eye e does not draw focus's transparent objects (null: it does; "": off).
const char* g_fwdTDlssWhy = nullptr;  // quad (SetTransparentDlssWhy); null in the smoke
const char* TransparentWhy(int e) {
    if (!g_fwdT) return "";
    if (const char* why = LiveWanted(e)) return *why ? why : "the live forward pass is off (mvr_forward)";
    if (g_shot.armed || g_fshot.armed) return "shot frame";
    if (g_ltMapFrame) return "task map frame";
    if (g_fwdOk[e] != g_frame) return "focus's forward (CPhase3Render) not from outer in this frame";
    if (g_fwdPairFrame[e] != g_frame || !g_fwdPair[e][0] || !g_fwdPair[e][1])
        return "the forward pass's color and depth not known";
    if (g_fwdTDlssWhy) return g_fwdTDlssWhy;
    return nullptr;
}

// O3: outer's CForwardRender begins; its MVR part waits for the eye's forward color and depth.
void TransparentBegin(uint8_t* task, int e) {
    if (const char* why = TransparentWhy(e)) {
        g_keep = FwdKeep{};
        if (*why) {
            for (FwdTStats* st : {&g_ts, &g_ttot}) ++st->passes[e];
            TransparentReason(e, why);
        }
        return;
    }
    NoteForwardColors(e);
    Pass& p = g_p;
    ResetLastTex();
    p = Pass{};
    p.part = PartWait;
    p.eye = e;
    p.task = task;
    p.t0 = NowMs();
    p.forward = p.live = p.fwdT = true;
}

// Diagnosis for benchmarks (SetOuterRSkip): the frame time without outer R's G-buffer and forward passes. The group
// skips their recording and their rendering, and the rest of the frame goes on as after a pass that went well: focus R's
// early SSAO and lights, its skipped tasks, its velocity pass. The right eye's picture is wrong meanwhile.
struct OuterRSkip {
    bool on = false;
    uint64_t gbuf = 0, forward = 0;  // the frame whose recording was skipped (then its rendering is skipped too)
    uint64_t frames = 0, ran = 0;
    const char* why = nullptr;  // the latest frame that ran the passes: why
};
OuterRSkip g_rSkip;

// Only right after a frame in which outer R's passes gave focus its views (or were skipped).
bool OuterRSkipOn() { return g_rSkip.on; }
const char* OuterRSkipWhy() {
    const Stash& s = g_stash[1];
    if (!g_enabled || !g_forwardOn || g_mode != Mode::Skip || g_early != 1) return "MVR's G-buffer or forward pass is off";
    if (g_shot.armed || g_fshot.armed || g_ltMapFrame) return "shot or task map frame";
    if (!s.valid || s.frame + 1 != g_frame) return "no G-buffer pass of outer R in the frame before";
    if (g_fwdOk[1] + 1 != g_frame) return "no forward pass of outer R in the frame before";
    return nullptr;
}

// Outer R's four tasks; true = skip it.
bool OuterRSkipTask(uintptr_t vt) {
    OuterRSkip& r = g_rSkip;
    if (vt == g_buildVt) {
        if (!r.on) return false;
        if (const char* why = OuterRSkipWhy()) {
            ++r.ran;
            r.why = why;
            return false;
        }
        r.gbuf = g_frame;
        ++r.frames;
        return true;
    }
    if (vt == g_phase1Vt) {
        if (r.gbuf != g_frame) return false;
        g_stash[1].frame = g_frame;
        return true;
    }
    if (g_phase3BuildVt && vt == g_phase3BuildVt) {
        if (r.gbuf != g_frame) return false;
        r.forward = g_frame;
        return true;
    }
    if (g_phase3Vt && vt == g_phase3Vt) {
        if (r.forward != g_frame) return false;
        g_fwdDone[1] = g_frame;
        if (!LiveWanted(1)) g_fwdOk[1] = g_fwdPairFrame[1] = g_frame;  // else focus R draws its own, as without the skip
        return true;
    }
    return false;
}

// CPhase3Render (build = false) or focus's CPhase3BuildCommandThread (build = true) of an eye group. Outer's starts the
// forward test (B9c, eye L in a forward test shot) or the live forward pass (B9d); a focus group's is skipped (true)
// when outer's live pass put view 1 into its clones this frame, the build only together with the render.
bool Phase3Task(uint8_t* task, int group, bool build) {
    if (group <= kOuterR) {
        if (build) return false;
        if (g_fshot.armed && group == kOuterL) {
            ForwardTask(task, group);
            return false;
        }
        const char* why = LiveWanted(group);
        if (!why)
            PassBegin(task, group, true, true);
        else
            g_fwdDone[group & 1] = g_frame;
        if (why && *why) FwdReason(group, why);
        return false;
    }
    const int eye = group - kFocusL;
    if (g_fshot.armed && eye == 0 && !build) ForwardTask(task, group);  // the test's comparison: focus L's own pass
    if (!g_forwardOn) return false;
    const bool ok = g_fwdOk[eye] == g_frame && g_focus[eye].early;
    if (build) {
        if (ok) {
            ++g_fs.buildSkipped[eye];
            ++g_ftot.buildSkipped[eye];
            ++g_testLive.buildSkipped;
            return true;
        }
        g_buildRan[eye] = g_frame;
        return false;
    }
    if (ok && g_buildRan[eye] != g_frame) {
        ++g_fs.skipped[eye];
        ++g_ftot.skipped[eye];
        ++g_testLive.focusSkipped;
        g_fwdSkipFrame[eye] = g_frame;
        return true;
    }
    if (ok) FwdReason(eye, "focus's CPhase3BuildCommandThread ran before outer's forward pass was done");
    ++g_fs.own[eye];
    ++g_ftot.own[eye];
    return false;
}

// B19: why focus's own live track map is drawn in this frame (null: skipped; "": the setting is off).
const char* LiveTrackWhy(int eye) {
    if (!g_ltOn) return "";
    if (g_ltStopped) return "stopped: a draw in a focus group read the map it had skipped";
    return FromOuterWhy(eye);
}

void EarlyMapRefused(int eye, const char* why) {
    if (eye < 0 || eye > 1 || !why || !*why) return;
    char b[200];
    snprintf(b, sizeof(b), "%s %s", kEye[eye], why);
    AddReason(g_lts.earlyReasons, b);
    AddReason(g_ltot.earlyReasons, b);
}

bool EarlyMapWanted(int eye) {
    if (!On() || !g_ltEarlyOn || !g_ltRenderVt || !g_ltBuildVt || eye < 0 || eye > 1) return false;
    if (g_ltMvrFrame[eye] == g_frame) return false;  // outer's CLiveTrackRender drew it with MVR
    if (g_ltEarlyFrame[eye] == g_frame) return false;  // focus R's: it ran in outer L's group (the four views)
    const Win& w = g_win[eye];
    const char* why = !g_enabled                        ? "MVR G-buffer off (hotkey)"
                      : !g_forwardOn && !g_gbufPsOn     ? ""  // view 1 reads no map (nothing counted)
                      : g_mode != Mode::Skip            ? "a diagnosis mode of the G-buffer is on"
                      : g_shot.armed || g_fshot.armed   ? "shot frame"
                      : g_ltMapFrame                    ? "task map frame"
                      : !w.valid || w.frame != g_frame  ? "no focus window in this frame"
                                                        : nullptr;
    if (why) EarlyMapRefused(eye, why);
    return why == nullptr;
}

void EarlyMapEnd(int eye, double ms, bool ok) {
    if (eye < 0 || eye > 1) return;
    for (LtStats* s : {&g_lts, &g_ltot}) {
        ++s->earlyRuns[eye];
        s->earlyMs[eye] += ms;
        if (!ok) ++s->earlyFaults;
    }
    if (ok) g_ltEarlyFrame[eye] = g_frame;
    const LtCompare& m = g_ltCmp;
    if (ok && m.shotFrame == g_frame)
        Protect("EarlyMapEnd (compare)", [&] {
            Internal in;
            clones::RawScope raw;
            for (int k = 0; k < m.n[eye]; ++k) {
                ID3D11Texture2D* t = FocusViewTarget(m.orig[eye][k]);
                if (t && DescOf(t).ArraySize >= 3) {  // focus's slice of the game's array
                    const int fs = FocusViewSliceOf(m.orig[eye][k], eye);
                    t = fs ? LtScratch(Imm(), g_ltCmp.early[eye][k], t, (UINT)fs) : nullptr;
                }
                if (t) shots::Grab(Imm(), t, eye * 2 * kLtCmpTargets + 2 * k + 1);
            }
        });
}

void SetOuterRSkip(bool on) {
    OuterRSkip& r = g_rSkip;
    if (on == r.on) return;
    if (!on)
        Log("MVR DIAGNOSIS: outer R's G-buffer and forward passes skipped in %llu frames, run in %llu%s%s",
            (unsigned long long)r.frames, (unsigned long long)r.ran, r.why ? "; the latest because: " : "",
            r.why ? r.why : "");
    else
        Log("MVR DIAGNOSIS: outer R's G-buffer and forward passes are skipped from now on (the right eye's picture is "
            "wrong)");
    const uint64_t gbuf = r.gbuf, forward = r.forward;
    r = OuterRSkip{};
    r.on = on;
    r.gbuf = gbuf;  // a frame that began with the skip ends with it
    r.forward = forward;
}
bool GetOuterRSkip() { return g_rSkip.on; }

void SetFourViews(int mode) {
    FourState& f = g_four;
    mode = std::clamp(mode, 0, kFourModes - 1);
    if (mode == GetFourViews()) return;
    const bool on = mode != 0;
    if (f.forward && !f.observe && mode != 3 && !g_rightFns.want) clones::DropRight();  // outer R's own copies go
    f.on = on;
    f.observe = mode == 2 || mode == 4;
    f.forward = mode >= 3;
    f.fault = false;
    for (FourGate& g : f.g) g = FourGate{};
    f.look = FourLook{};
    f.shared.clear();
    f.note = 0;
    if (on) fourviews::ResetFault();
    Log("MVR four views: %s%s (frame %llu)",
        f.observe ? "ONLY WATCHED (the frames are drawn as without them, every obstacle is counted)"
        : on      ? "ON"
                  : "OFF (outer R draws its own G-buffer)",
        f.forward ? ", the forward pass too" : "", (unsigned long long)g_frame);
}
void SetFourPairs(bool on) {
    if (on == g_pairs.on) return;
    const uint64_t hold = g_pairs.hold;
    g_pairs = FourPairs{};
    g_pairs.hold = hold;
    g_pairs.on = on;
    Log("MVR four views: focus %s (frame %llu)", on ? "by NVIDIA Multi-View Rendering, an instance per eye" : "by instances of its own", (unsigned long long)g_frame);
}
bool GetFourPairs() { return g_pairs.on; }
int GetFourViews() { return !g_four.on ? 0 : (g_four.observe ? 2 : 1) + (g_four.forward ? 2 : 0); }
bool FourLightsWanted() {
    const char* why = FourFwdWhy();
    if (why && *why) FourWhyNot(GateF, why);
    return !why;
}
bool RightLightsBegin() {
    bool ok = false;
    FourGuard("outer R's early SSAO and lights", [&] {
        if (g_earlyOk[1] != g_frame) return FourWhyNot(GateF, "focus R's SSAO and lights did not run early in this frame");
        if (!FourGive(Imm(), g_four.targets, false, true)) return FourWhyNot(GateF, "outer R's G-buffer could not go into its own copies");
        SetRight(true);
        ok = true;
    });
    return ok;
}
void RightLightsEnd(double ms, bool ok) {
    FourState& f = g_four;
    SetRight(false);
    if (!ok) return FourWhyNot(GateF, "an engine fault in outer R's early SSAO and lights");
    f.lit = g_four_lit = g_frame;
    for (FourStats* st : {&f.st, &f.tot}) {
        ++st->lit;
        st->litMs += ms;
    }
}
void RightLightsRefused(const char* why) { FourWhyNot(GateF, why); }
void OuterRBegin() {
    if (!g_four.on || g_four.fwd != g_frame) return;
    SetRight(true);
    g_four_rightIn = true;
    Protect("outer R's kept copies", [&] { FourKeepPair(); });
}
void OuterREnd() {
    if (!g_four_rightIn) return;
    g_four_rightIn = false;
    SetRight(false);
    sunfx::KeepBonnet();
}
void TestRight(const RightFns& fns) { g_rightFns = fns; }
bool FourViewsWanted() { return g_four.on && On() && g_enabled; }
bool FourMapOfR() {
    return g_four.want == g_frame && g_four.lt == g_frame && g_ltOuters && g_ltEarlyFrame[0] == g_frame && g_ltEarlyFrame[1] != g_frame;
}
void TestFour(WantFourFn want, NativeFn scratch) {
    g_wantFourFn = want;
    g_scratchFn = scratch;
}
void TestFourFault(int draw) { g_testFourFault = draw; }
void TestPairFault(bool on) { g_testPairFault = on; }
void TestFourVerify(bool on) { g_testVerify = on; }
TestFourState TestFourGet() {
    const FourStats& s = g_four.tot;
    const FourGate& g = g_four.g[GateG];
    TestFourState t{s.frames, s.ran, s.falls, s.draws, s.ltDraws, s.tailDraws, s.sunDraws, s.would, g.ready, g.stops,
                    g.whyFrame == g_frame ? g.why : g.watchBad};
    t.lit = s.lit;
    t.litGiven = s.litGiven;
    t.fwd = s.fwd;
    t.fwdDraws = s.fwdDraws;
    t.verified = g_trk.fourChecks + g_trkTot.fourChecks;
    t.mismatched = g_trk.misFour + g_trkTot.misFour;
    t.fwdWould = s.fwdWould;
    t.litDraws = s.litDraws;
    t.litWrites = s.litWrites;
    for (int e = 0; e < 2; ++e)
        for (int k = 0; k < 3; ++k) t.effectsIn += s.effects[e][1][k], t.effectsOut += s.effects[e][0][k];
    t.fwdStops = g_four.g[GateF].stops;
    t.pairDraws = s.pairDraws;
    t.pairNot = s.pairNot;
    t.pairWhy = PairsWhy() ? PairsWhy() : g_pairs.ready ? "" : g_pairs.hold > g_frame ? "a pause after a shader without one" : "its shaders are being made";
    t.fwdWhy = g_four.g[GateF].whyFrame == g_frame ? g_four.g[GateF].why : g_four.g[GateF].watchBad;
    for (const auto* v : {&g_four.maps, &g_four.targets, &g_four.masks, &g_four.halves, &g_four.own})
        for (const FourTarget& e : *v) t.held += e.arr != nullptr;
    for (const TailCopy& e : g_four.tail) t.held += e.arr != nullptr;
    for (const VelDepth& e : g_velRight) t.held += e.tex != nullptr;
    for (const FourBlock& b : g_four.blocks) t.blocks.push_back({FourBlockText(b), b.n, b.frames, b.stops, b.soft});
    return t;
}

void SetLiveTrackEarly(bool on) { g_ltEarlyOn = on; }
void SetLiveTrackMvr(int mode) { g_ltMvr = mode >= 0 && mode <= 2 ? mode : 0; }
int GetLiveTrackMvr() { return g_ltMvr; }
const char* LiveTrackMvrName(int mode) {
    return mode == 1 ? "on" : mode == 2 ? "COMPARE (diagnosis: the early run's map is used)" : "off";
}
bool GetLiveTrackEarly() { return g_ltEarlyOn; }

void SetForwardRenderVtable(uintptr_t vt) {
    g_fwdRenderVt = vt;
    if (!g_installed) return;
    if (vt)
        Log("MVR forward transparent: CForwardRender found (vtable AMS2AVX.exe+0x%llX); outer's draws focus's "
            "transparent objects: %s",
            (unsigned long long)(vt - hooks::ExeBase()),
            g_fwdT == 2 ? "on" : g_fwdT ? "on, always copying" : "off");
    else
        Log("MVR forward transparent: no CForwardRender in the outer groups; focus draws its own transparent objects");
}
void SetPostForwardVtable(uintptr_t vt) { g_blurVt = vt; }
void SetForwardTransparent(int mode) {
    g_fwdT = std::clamp(mode, 0, 2);
    if (g_fwdT != 2) g_keep = FwdKeep{};
}
void NoteCopy(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT subresource) {
    if (!g_keep.armed || !dst || c != Imm()) return;
    Protect("Copy (O3 keep)", [&] {
        // the kept copies have one mip: the subresource is the slice
        const unsigned slices = subresource == UINT_MAX ? 15u : subresource < 4 ? 1u << subresource : 0u;
        KeepLose(KeepBits(dst, slices), KeepLostCopy);
    });
}
int GetForwardTransparent() { return g_fwdT; }
void SetForwardTransparentLate(bool on) { g_fwdTLate = on; }
bool GetForwardTransparentLate() { return g_fwdTLate; }
void SetTransparentDlssWhy(const char* why) { g_fwdTDlssWhy = why; }
const char* TransparentFromOuterWhy(int eye) {
    if (eye < 0 || eye > 1) return "not a focus group";
    if (!g_fwdT) return "off";
    if (g_fwdTOk[eye] != g_frame) return "outer's CForwardRender did not draw them in this frame";
    return FromOuterWhy(eye);
}
void TransparentFocus(int eye, bool emptied, bool cullSkipped, unsigned kept, unsigned low) {
    if (eye < 0 || eye > 1) return;
    for (FwdTStats* st : {&g_ts, &g_ttot}) {
        st->focusEmptied[eye] += emptied;
        st->cullSkipped[eye] += cullSkipped;
        st->lateKept += kept;
        st->lateLow += low;
    }
}
bool SunMasksFromOuter(int eye) { return eye >= 0 && eye < 2 && g_masksFilled[eye] == g_frame; }

const char* FromOuterWhy(int eye) {
    if (eye < 0 || eye > 1) return "not a focus group";
    if (!On()) return "MVR off";
    if (!g_enabled) return "MVR G-buffer off (hotkey)";
    if (g_shot.armed || g_fshot.armed) return "shot frame";
    if (g_ltMapFrame) return "task map frame";
    const FocusState& f = g_focus[eye];
    if (!f.decided || !f.skip || !f.early) return "focus's G-buffer, SSAO and lights not from outer in this frame";
    if (!g_forwardOn || g_fwdOk[eye] != g_frame) return "focus's forward not from outer in this frame";
    return nullptr;
}

// B19: a focus group's CLiveTrackBuildCommandThread (build) or CLiveTrackRender; true = skip it.
bool LiveTrackTask(int group, bool build) {
    if (group < kFocusL) return false;
    const int eye = group - kFocusL;
    const char* why = LiveTrackWhy(eye);
    if (build) {
        if (why) return false;  // the render counts the reason
        g_ltBuildSkip[eye] = g_frame;
        ++g_lts.builds[eye];
        ++g_ltot.builds[eye];
        return true;
    }
    if (why && g_ltBuildSkip[eye] != g_frame) {  // the render replays what the build recorded
        ++g_lts.ran[eye];
        ++g_ltot.ran[eye];
        if (*why) {
            AddReason(g_lts.reasons, why);
            AddReason(g_ltot.reasons, why);
            g_ltLastWhy = why;
        }
        return false;
    }
    ++g_lts.skipped[eye];
    ++g_ltot.skipped[eye];
    if (g_ltot.skipped[eye] == 1)
        Log("MVR live track: focus %s skips its CLiveTrackBuildCommandThread and CLiveTrackRender (frame %llu; its "
            "G-buffer and forward read outer's map)", kEye[eye], (unsigned long long)g_frame);
    g_ltLastPs = nullptr;
    g_ltLastReads = false;
    g_ltWatch.store(eye, std::memory_order_relaxed);
    return true;
}

// B19: a draw in a focus group that skipped its map; one whose PS reads the map stops the skip.
void LiveTrackDraw(ID3D11DeviceContext* c) {
    const int eye = g_ltWatch.load(std::memory_order_relaxed);
    if (eye < 0 || eye > 1) return;
    ID3D11PixelShader* ps = nullptr;
    c->PSGetShader(&ps, nullptr, nullptr);
    if (ps) ps->Release();  // only compared
    if (ps != g_ltLastPs) {
        g_ltLastPs = ps;
        g_ltLastReads = ps && mvrps::InfoOfRt(ps).liveTrack;
    }
    ++g_lts.checked;
    ++g_ltot.checked;
    if (!g_ltLastReads) return;
    ++g_lts.reads;
    ++g_ltot.reads;
    if (g_ltStopped) return;
    g_ltStopped = true;
    Log("MVR live track: WARNING: focus %s drew with pixel shader %p, which reads the live track map the group skipped "
        "(frame %llu); focus draws its own map again from the next frame (mvr_livetrack_skip stopped until it is set on "
        "again)", kEye[eye], (void*)ps, (unsigned long long)g_frame);
}

// Mode 2: every 5 s a shot of both maps per eye and colour target (the pass's: LtToClones; the early run's: EarlyMapEnd),
// ended at the next frame start, with the pixel differences of each pair in the log.
void LtCompareShot() {
    static const char* const kNames[2 * 2 * kLtCmpTargets] = {
        "lt_L0_mvr", "lt_L0_early", "lt_L1_mvr", "lt_L1_early", "lt_L2_mvr", "lt_L2_early", "lt_L3_mvr", "lt_L3_early",
        "lt_R0_mvr", "lt_R0_early", "lt_R1_mvr", "lt_R1_early", "lt_R2_mvr", "lt_R2_early", "lt_R3_mvr", "lt_R3_early"};
    static const shots::Pair kPairs[2 * kLtCmpTargets] = {
        {0, 1, "live track L0 MVR vs early"},   {2, 3, "live track L1 MVR vs early"},
        {4, 5, "live track L2 MVR vs early"},   {6, 7, "live track L3 MVR vs early"},
        {8, 9, "live track R0 MVR vs early"},   {10, 11, "live track R1 MVR vs early"},
        {12, 13, "live track R2 MVR vs early"}, {14, 15, "live track R3 MVR vs early"}};
    LtCompare& m = g_ltCmp;
    const double now = NowMs();
    if (m.shotFrame || g_shot.armed || g_fshot.armed || shots::Active() || now - m.lastShotMs < 5000) return;
    if (!shots::Begin(kNames, 2 * 2 * kLtCmpTargets, kPairs, 2 * kLtCmpTargets)) return;
    m.shotFrame = g_frame;
    m.lastShotMs = now;
    ++m.shots;
    Log("MVR live track compare: shot %llu in frame %llu (lt_<eye><target>_mvr and _early)",
        (unsigned long long)m.shots, (unsigned long long)g_frame);
}

// Outer's CLiveTrackRender of eye `e`: focus's map as view 1 of MVR (mvr_livetrack_mvr), or why not (the early run
// draws it then; "": off, nothing counted).
void LtBegin(uint8_t* task, int e) {
    g_ltOuters = false;
    if (e == 0 && FourDecides()) {
        g_ltOuters = SrScene() || OuterCloned();
        if (g_ltOuters) return PassBegin(task, e, true, false, true);
    }
    if (!g_ltMvr || !g_ltEarlyOn) return;
    const Win& w = g_win[e];
    const char* why = !g_enabled                        ? "MVR G-buffer off (hotkey)"
                      : !g_forwardOn && !g_gbufPsOn     ? ""  // view 1 reads no map
                      : g_mode != Mode::Skip            ? "a diagnosis mode of the G-buffer is on"
                      : g_shot.armed || g_fshot.armed   ? "shot frame"
                      : g_ltMapFrame                    ? "task map frame"
                      : !w.valid || w.frame != g_frame  ? "no focus window in this frame"
                      : SrScene()                       ? "DLSS SR (outer's map at its render size)"
                      : OuterCloned()                   ? "outer smaller than the game's size"
                      : !mvrps::On()                    ? "the PS patch is off"
                      : g_p.part != PartNone            ? "another MVR pass is running"
                                                        : nullptr;
    if (why) return LtReason(e, why);
    if (g_ltMvr == 2 && e == 0) LtCompareShot();
    PassBegin(task, e, true, false, true);
}

bool BeforeTask(uint8_t* task, int group) {
    if (!On() || !task || group < kOuterL || group > kFocusR) return false;
    uintptr_t vt = 0;
    if (!hooks::TryRead(task, &vt, 8) || !vt) return false;
    if (g_fshot.armed && (vt == g_phase1Vt || (g_phase3Vt && vt == g_phase3Vt))) {
        g_probe = Probe{};
        g_probe.on = true;
        g_probe.group = group;
        g_probe.task = task;
        g_probe.name = vt == g_phase1Vt ? "CPhase1Render" : "CPhase3Render";
    }
    if (group == kOuterR && g_four.on) {
        bool skipR = false;
        FourGuard("outer R's task", [&] { skipR = FourSkipsR(vt); });
        if (skipR) return true;
    }
    if (group == kOuterL && g_four.on && g_four.forward) {  // the targets both outers draw into
        g_four.note = vt == g_phase1Vt                               ? SharedG
                      : vt == g_ssaoVt || vt == g_phase2Vt           ? SharedLit
                      : g_phase3Vt && vt == g_phase3Vt               ? SharedFwd
                                                                     : 0;
        g_four.noteTask = task;
        g_four.litAsk = FourLitWatched();
        g_four.litDsv = false;
        if (g_four.litAsk && vt == g_phase2Vt)
            for (FourStats* st : {&g_four.st, &g_four.tot}) ++st->litSeen;
    }
    if (g_four.forward && group <= kOuterR) g_four.fwdTask = g_phase3Vt && vt == g_phase3Vt ? task : nullptr;
    if (group == kOuterL && g_four.g[GateG].watch && ((g_ltRenderVt && vt == g_ltRenderVt) || vt == g_phase1Vt)) {
        g_four.watching = EnsureGpu(Imm());
        g_four.watchedLt = g_four.watchedLt || vt == g_ltRenderVt;
        g_four.watchTask = task;
        if (g_four.watching) FourLookStart(vt == g_ltRenderVt);
    }
    if (group == kOuterL && g_four.g[GateF].watch && g_phase3Vt && vt == g_phase3Vt && g_four_lit != g_frame) {
        g_four.watching = EnsureGpu(Imm());
        g_four.watchTask = task;
        if (g_four.watching) FourLookStart(false, true);
        if (g_four.observe) {
            const char* why = !g_ssaoVt || !g_phase2Vt || !g_phase3BuildVt ? "a task of the forward pass was not found" : LiveWanted(0);
            g_four.g[GateF].modesOk = !why;
            if (why) FourWhyNot(GateF, *why ? why : "the live forward pass is off (mvr_forward)");
        }
    }
    if (group == kOuterR && (g_rSkip.on || g_rSkip.gbuf == g_frame)) {
        bool skipR = false;
        Protect("BeforeTask", [&] { skipR = OuterRSkipTask(vt); });
        if (skipR) return true;
    }
    const bool build3 = g_phase3BuildVt && vt == g_phase3BuildVt;
    if ((g_phase3Vt && vt == g_phase3Vt) || build3) {
        bool skip3 = false;
        Protect("BeforeTask", [&] { skip3 = Phase3Task(task, group, build3); });
        if (skip3 && g_probe.task == task) g_probe = Probe{};
        return skip3;
    }
    if (g_fwdRenderVt && vt == g_fwdRenderVt) {  // O3: outer's draws focus's transparent objects
        g_four.checkTask = group == kOuterR && g_four_rightIn && EnsureGpu(Imm()) ? task : nullptr;
        if (group <= kOuterR)
            Protect("BeforeTask", [&] { TransparentBegin(task, group); });
        else
            Protect("BeforeTask", [&] { FocusForwardBegin(task, group - kFocusL); });
        return false;
    }
    if (g_blurVt && vt == g_blurVt) {
        if (g_fwdT) g_blur = {task, group, 0};
        return false;
    }
    if (g_ltRenderVt && (vt == g_ltRenderVt || (g_ltBuildVt && vt == g_ltBuildVt))) {
        bool skipLt = false;
        Protect("BeforeTask", [&] {
            if (group <= kOuterR) {
                if (vt == g_ltRenderVt) LtBegin(task, group);
                return;
            }
            skipLt = LiveTrackTask(group, vt == g_ltBuildVt);
        });
        return skipLt;
    }
    const bool late = vt == g_ssaoVt || vt == g_phase2Vt;  // after the G-buffer pair: skipped only after an early run
    if (vt != g_phase1Vt && vt != g_buildVt && !late) return false;
    bool skip = false;
    Protect("BeforeTask", [&] {
        if (group <= kOuterR) {
            if (vt == g_phase1Vt) PassBegin(task, group, false);
            return;
        }
        const int eye = group - kFocusL;
        FocusState& f = g_focus[eye];
        if (late) {
            if (f.decided && f.early && (vt == g_ssaoVt ? !f.ssaoAgain : f.earlyLights)) {
                ++g_st.earlySkipped[eye];
                ++g_tot.earlySkipped[eye];
                skip = true;
            }
            return;
        }
        if (!f.decided) {
            f.decided = true;
            const char* why = g_enabled ? Decide(eye) : "off";
            f.skip = why == nullptr;
            if (why && g_enabled) Own(eye, why);
            if (g_lastSkip[eye] >= 0 && g_lastSkip[eye] != (int)f.skip) {
                ++g_st.switches[eye];
                ++g_tot.switches[eye];
            }
            g_lastSkip[eye] = f.skip;
        }
        // mvr_gbuffer_with_forward: outer's G-buffer only with outer's forward pass of this frame. The first of the
        // pair decides (the build records what the render replays).
        if (!f.gbufSeen) {
            f.gbufSeen = true;
            if (f.skip && g_gbufWithFwd && g_mode == Mode::Skip && g_forwardOn) {
                if (g_fwdDone[eye] != g_frame) {
                    if (!g_gbufEarlyLogged[eye]) {
                        g_gbufEarlyLogged[eye] = true;
                        Log("MVR G-buffer: focus %s's G-buffer task ran before outer's live forward pass of the eye ended "
                            "(frame %llu): outer's G-buffer kept", kEye[eye], (unsigned long long)g_frame);
                    }
                } else if (g_fwdOk[eye] != g_frame) {
                    f.skip = f.early = f.earlyLights = false;
                    g_lastSkip[eye] = 0;
                    Own(eye, "the live forward pass not from outer in this frame (mvr_gbuffer_with_forward)");
                }
            }
        }
        if (f.skip && g_mode != Mode::Skip && g_mode != Mode::SkipRaw) {  // the engine runs both tasks
            const bool fill = g_mode == Mode::Overwrite || g_mode == Mode::NoDepth;
            if (vt == g_phase1Vt && fill) {  // the stash goes on top after CPhase1Render
                t_fillTask = task;
                t_fillEye = eye;
                t_fillDepth = g_mode != Mode::NoDepth;
            }
            return;
        }
        if (f.skip) {
            if (vt == g_phase1Vt) {
                // An early run filled the clones before focus's SSAO and lights (mode 5: again, diagnosis).
                if (!f.early || f.refill) Fill(Imm(), eye);
                ++g_st.skipped[eye];
                ++g_tot.skipped[eye];
            }
            ++g_test.focusSkipped;
            skip = true;
            return;
        }
        if (vt == g_phase1Vt && eye == 0 && g_shot.armed && !g_shot.focusBefore) {
            ShotFocusBefore(Imm());
            t_focusTask = task;
        }
    });
    if (skip && g_probe.task == task) g_probe = Probe{};  // a skipped task draws nothing
    return skip;
}

// A fault in the end of outer's live forward pass: the game's state goes back, focus's forward pass of this frame runs
// in its own group, the G-buffer pass and the next frames' forward passes go on. After kLiveFaultLimit faults the live
// forward pass stays off for the session (g_liveFaultOff). A fault in the recovery itself turns MVR off (Fail).
constexpr unsigned kLiveFaultLimit = 3;
unsigned g_liveFaults = 0;
unsigned g_fwdTFaults = 0;  // O3's own: after the limit only O3 stays off

void LiveFault(const char* where, unsigned long code) {
    Pass& p = g_p;
    const int e = p.eye & 1;
    const char* step = t_step;
    t_step = nullptr;
    t_internal = false;
    ID3D11DeviceContext* c = Imm();
    const bool mvrPart = p.part == PartMvr;  // the game's state may still be MVR's
    const bool fwdT = p.fwdT;
    if (mvrPart && (!c || !Guard([&] { RestoreGame(c, true); }))) {
        t_step = step;
        return Fail(where, code);
    }
    if (p.family && !fwdT) {  // the four views: outer L keeps what the pass drew, and the next frames go the old way
        Guard([&] { FourKeepOuterL(c, mvrPart); });
        g_four.fault = true;
        FourStop("an exception at the end of the pass");
    }
    t_pass = false;
    Guard([&] { ReleasePassRefs(p); });
    p = Pass{};
    if (fwdT) {  // O3: CPhase3Render's pass is done, only focus's transparent objects are drawn by focus
        TransparentReason(e, "a fault at the end of outer's CForwardRender");
        const bool off = ++g_fwdTFaults >= kLiveFaultLimit;
        if (off) SetForwardTransparent(0);
        Log("MVR forward transparent: ERROR: exception 0x%08lX in %s%s%s; focus %s draws its own transparent objects in "
            "this frame%s",
            code, where, step ? ", at " : "", step ? step : "", kEye[e], off ? " and from now on in this session" : "");
        return;
    }
    g_fwdDone[e] = g_frame;
    FwdReason(e, "a fault at the end of outer's pass");
    ++g_liveFaults;
    g_liveFaultOff = g_liveFaults >= kLiveFaultLimit;
    Log("MVR forward: ERROR: exception 0x%08lX in %s%s%s; focus %s's forward pass runs in its own group in this frame, "
        "MVR goes on%s",
        code, where, step ? ", at " : "", step ? step : "", kEye[e],
        g_liveFaultOff ? "; the live forward pass is off for this session after this many faults (the G-buffer pass "
                         "from outer goes on)"
                       : "");
}

template <class F>
void ProtectLive(const char* where, F&& f) {
    unsigned long code = 0;
    __try {
        f();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        LiveFault(where, code);
    }
}

void AfterTask(uint8_t* task) {
    if (!task) return;
    if (g_probe.on && task == g_probe.task) {
        if (!g_probe.done)
            Log("MVR jitter probe (frame %llu): %s %s drew nothing with VS slot 12 bound", (unsigned long long)g_frame,
                kGroupName[g_probe.group], g_probe.name);
        g_probe = Probe{};
    }
    // Each step under its own name, with the eye and the frame, so a fault's log line says which one it was.
    char where[128];
    if (task == t_fillTask) {
        const int eye = t_fillEye;
        t_fillTask = nullptr;
        t_fillEye = -1;
        snprintf(where, sizeof(where), "AfterTask: fill of focus %s's G-buffer, frame %llu", eye == 0 ? "L" : "R",
                 (unsigned long long)g_frame);
        Protect(where, [&] {
            Fill(Imm(), eye, t_fillDepth);
            ++g_st.overwrites[eye];
            ++g_tot.overwrites[eye];
        });
        return;
    }
    if (task == t_focusTask) {
        t_focusTask = nullptr;
        snprintf(where, sizeof(where), "AfterTask: shot of the focus G-buffer, frame %llu", (unsigned long long)g_frame);
        Protect(where, [&] { ShotFocusAfter(Imm()); });
        return;
    }
    if (task == t_fwdFocusTask) {
        t_fwdFocusTask = nullptr;
        snprintf(where, sizeof(where), "AfterTask: shot of the focus forward pass, frame %llu",
                 (unsigned long long)g_frame);
        Protect(where, [&] { ShotForwardFocus(Imm()); });
        return;
    }
    if (g_ff.task && task == g_ff.task) FocusForwardEnd();
    if (g_blur.task && task == g_blur.task) BlurEnd();
    if (g_four.note && task == g_four.noteTask) g_four.note = 0;
    if (task == g_four.fwdTask) g_four.fwdTask = nullptr;
    if (task == g_four.checkTask) g_four.checkTask = nullptr;
    struct WatchEnd {
        uint8_t* task;
        ~WatchEnd() {
            if (!g_four.watching || g_four.watchTask != task) return;
            g_four.watching = false;
            uintptr_t vt = 0;
            if (hooks::TryRead(task, &vt, 8) && (vt == g_phase1Vt || vt == g_phase3Vt)) FourWatchEnd(vt == g_phase1Vt ? GateG : GateF);
        }
    } watchEnd{task};
    if (g_p.part == PartNone || task != g_p.task) return;
    snprintf(where, sizeof(where), "AfterTask: end of outer %s's %s pass (part %s), frame %llu",
             g_p.eye == 0 ? "L" : "R",
             g_p.fwdT ? "transparent" : g_p.live ? "live forward" : g_p.lt ? "live track" : g_p.forward ? "forward test"
                                                                                                        : "G-buffer",
             g_p.part == PartWait ? "wait" : g_p.part == PartMvr ? "MVR" : "tail", (unsigned long long)g_frame);
    t_step = nullptr;
    if (g_p.live)
        ProtectLive(where, [&] { PassEnd(Imm()); });
    else
        Protect(where, [&] { PassEnd(Imm()); });
    t_step = nullptr;
}

namespace {

// View 1's rows for a target of another size (a, b: its focus clone's share of it) or, with 0, for the pass's own
// targets. The PS rows follow them (PsRows reads the VS rows).
void SetRows(ID3D11DeviceContext* c, double a, double b, UINT tw = 0, UINT th = 0, UINT cw = 0, UINT ch = 0) {
    Pass& p = g_p;
    const UINT jit[4] = {tw, th, cw, ch};
    if (p.otherA == a && p.otherB == b && !memcmp(p.otherJit, jit, sizeof(jit))) return;
    p.otherA = a;
    p.otherB = b;
    memcpy(p.otherJit, jit, sizeof(jit));
    BuildRows(p, g_win[p.eye]);
    UploadRows(c);
    if (p.inst) p.vpCheck = true;
    Internal in;
    if (p.forward) {
        float r[dxbc::kMvrPsRows][4];
        PsRows(p, r);
        c->UpdateSubresource(g_g.psRowsCb.Get(), 0, nullptr, r, 0, 0);
    }
}

// A bind of targets of another size than outer's in the live forward pass: null when view 1 can draw them (all of one
// size, single-sample 2D textures without mips whose focus clones of their own are the same fraction of focus's size
// as they are of outer's, within a pixel of rounding; their size in tw, th, the clones' in cw, ch), else why not.
const char* OtherWhy(UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv, UINT& tw, UINT& th,
                     UINT& cw, UINT& ch) {
    Pass& p = g_p;
    tw = th = cw = ch = 0;
    if (!g_fwdOther) return "mvr_forward_other off";
    if (!p.live) return "not the live pass";
    auto one = [&](ID3D11View* v, bool twoD) -> const char* {
        if (!v) return nullptr;
        if (!twoD) return "not a 2D view";
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        bool ok = false;
        const D3D11_TEXTURE2D_DESC d = DescOf(r.Get(), &ok);
        if (!ok) return "not a 2D texture";
        if (d.ArraySize != 1 || IsNative(r.Get())) return "an array";
        if (d.SampleDesc.Count != 1) return "multisampled";
        if (d.MipLevels != 1) return "with mips";
        if (tw && (d.Width != tw || d.Height != th)) return "targets of different sizes bound together";
        tw = d.Width;
        th = d.Height;
        if (FocusSliceOf(r.Get(), p.eye)) return "focus's clone is a slice of an array";
        ID3D11Texture2D* clone = FocusTarget(r.Get());
        if (!clone || (ID3D11Resource*)clone == r.Get()) return "no focus clone of its own";
        D3D11_TEXTURE2D_DESC fd{};
        clone->GetDesc(&fd);
        if (fd.Format != d.Format || fd.SampleDesc.Count != 1 || fd.ArraySize != 1) return "focus's clone of another format";
        if (cw && (fd.Width != cw || fd.Height != ch)) return "focus's clones of different sizes";
        cw = fd.Width;
        ch = fd.Height;
        if (p.corner) return nullptr;  // the shares below
        const double ex = (double)tw * p.fw / p.w, ey = (double)th * p.fh / p.h;
        if (cw > tw || ch > th || std::fabs(cw - ex) > 1.0 || std::fabs(ch - ey) > 1.0)
            return "focus's clone not the same fraction of focus's size";
        return nullptr;
    };
    for (UINT i = 0; i < n && rtv; ++i) {
        if (!rtv[i]) continue;
        D3D11_RENDER_TARGET_VIEW_DESC vd{};
        rtv[i]->GetDesc(&vd);
        if (const char* w = one(rtv[i], vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D)) return w;
    }
    if (dsv) {
        D3D11_DEPTH_STENCIL_VIEW_DESC vd{};
        dsv->GetDesc(&vd);
        if (const char* w = one(dsv, vd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D)) return w;
    }
    if (!tw) return "no target";
    if (p.corner) {
        // Outer's targets are 1/2 or 1/4 of outer's size and focus's clones the same share of focus's: the copies at
        // the slices' share, with the viewport mapped the same way (MapScaled), so view 0 lands in outer's corner and
        // view 1 on focus's clone through the pass's own rows.
        D3D11_VIEWPORT o{0, 0, (float)tw, (float)th, 0, 1}, f{0, 0, (float)cw, (float)ch, 0, 1};
        float ko = 0, kf = 0;
        if (!MapScaled(o, p.w, p.h, p.sw, p.sh, &ko) || ko == 1)
            return "a target not 1/2 or 1/4 of outer's size (corner layout)";
        if (!MapScaled(f, p.fw, p.fh, p.fw, p.fh, &kf) || kf != ko)
            return "focus's clone not the same share of focus's size (corner layout)";
        p.otherTw = tw;
        p.otherTh = th;
        p.otherAw = std::max((UINT)o.Width, cw);
        p.otherAh = std::max((UINT)o.Height, ch);
        p.otherCw = cw;
        p.otherCh = ch;
    }
    return nullptr;
}

// View 1's rows for targets of another size: scaled to their clones' corner, or in the corner layout the pass's own
// (the copies are at the slices' share).
void OtherRows(ID3D11DeviceContext* c, UINT tw, UINT th, UINT cw, UINT ch) {
    if (g_p.corner)
        SetRows(c, 0, 0, tw, th, cw, ch);
    else
        SetRows(c, (double)cw / tw, (double)ch / th, tw, th, cw, ch);
}

// The bound views all have copies that view 1 drew into earlier in this pass.
bool OtherMapped(UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    auto mapped = [](ID3D11View* v) {
        int k = -1;
        return !v || (FindView(v, &k) && k >= 0 && k < (int)g_copies.size() && g_copies[k].other);
    };
    for (UINT i = 0; i < n && rtv; ++i)
        if (!mapped(rtv[i])) return false;
    return mapped(dsv);
}

// A view of the game whose copy view 1 draws into as a target of another size in this pass (its clears go there).
bool OtherCopyView(ID3D11View* v) {
    int k = -1;
    return v && FindView(v, &k) && k >= 0 && k < (int)g_copies.size() && g_copies[k].other;
}

// The copies behind the mapped views of a bind of another size become Copy::other.
void MarkOther(UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    for (UINT i = 0; i < n && rtv; ++i)
        if (const int k = CopyOfView(rtv[i]); k >= 0) g_copies[k].other = true;
    if (const int k = CopyOfView(dsv); k >= 0) g_copies[k].other = true;
}

// The first draw into targets of another size that qualify (Pass::otherCand): their copies are bound in place of the
// game's views, view 1's rows scaled to their clones' corner. False: they stay one view (the pass fails at its end).
bool SwitchOther(ID3D11DeviceContext* c) {
    Pass& p = g_p;
    p.otherCand = false;
    UINT tw = 0, th = 0, cw = 0, ch = 0;
    if (const char* why = OtherWhy(p.otherN, p.otherRtv, p.otherDsv, tw, th, cw, ch)) {
        p.otherWhy = why;
        return false;
    }
    ID3D11RenderTargetView* ro[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dout = nullptr;
    for (UINT i = 0; i < p.otherN; ++i)
        if (p.otherRtv[i] && !(ro[i] = ArrayRtv(c, p.otherRtv[i]))) {
            p.otherWhy = "no copy of a target of another size";
            return false;
        }
    if (p.otherDsv && !(dout = ArrayDsv(c, p.otherDsv))) {
        p.otherWhy = "no copy of a target of another size";
        return false;
    }
    MarkOther(p.otherN, ro, dout);
    for (UINT i = 0; i < p.otherN; ++i) MarkPending(ro[i]);
    MarkPending(dout);
    p.viewSlice = 1;  // two-slice copies (SetViews below, at the draw)
    {
        Internal in;
        c->OMSetRenderTargets(p.otherN, ro, dout);
    }
    p.paused = false;
    p.other = true;
    ++p.otherMaps;
    OtherRows(c, tw, th, cw, ch);
    if (p.inst) {
        SetPassViewport(c, true);
    } else if (p.corner) {  // the viewport the game set while paused: the slices' share
        p.vpOuter = !p.vsPatched;
        if (p.vsPatched) SetPassViewport(c, true);
    }
    FlushPending(c, FillReason::Draw);
    if (!g_fwdOtherLogged && p.corner) {
        g_fwdOtherLogged = true;
        Log("MVR forward: outer %s's live pass draws into targets of another size (%u x %u; focus's clones %u x %u) in "
            "the corner layout: copies %u x %u (the slices' share), outer in the corner of slice 0, view 1's rows as the "
            "pass's own",
            kEye[p.eye & 1], tw, th, cw, ch, p.otherAw, p.otherAh);
    } else if (!g_fwdOtherLogged) {
        g_fwdOtherLogged = true;
        Log("MVR forward: outer %s's live pass draws into targets of another size (%u x %u; focus's clones %u x %u): "
            "view 1 into their corner of slice 1 (rows a %.5f, b %.5f), the pass's own targets a %.5f, b %.5f",
            kEye[p.eye & 1], tw, th, cw, ch, (double)cw / tw, (double)ch / th, (double)p.fw / p.sw,
            (double)p.fh / p.sh);
    }
    return true;
}

}  // namespace

bool MapTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv,
                ID3D11RenderTargetView** rtvOut, ID3D11DepthStencilView** dsvOut) {
    MapBind(c, n, rtv, dsv);
    if (g_keep.armed && c == Imm()) Protect("MapTargets (O3 keep)", [&] { KeepBind(n, rtv, dsv); });
    if (g_four.note && !t_internal && c == Imm()) FourGuard("a noted bind", [&] {
        for (UINT i = 0; i < n && rtv; ++i) FourNoteTarget(rtv[i]);
        FourNoteTarget(dsv);
        if (FourLitWatched()) {
            g_four.litAsk = false;
            g_four.litDsv = FourGbufDsv(dsv) && !DsvReadOnly(dsv);
        }
    });
    if (g_track && !t_internal && c == Imm()) {  // B9d: an early run's writes into focus's clones
        for (UINT i = 0; i < n && rtv; ++i) NoteWritten(rtv[i]);
        NoteWritten(dsv);
    }
    if (!t_internal && c == Imm()) g_velBound.store(-1, std::memory_order_relaxed);
    if (g_p.fwdT && !t_internal && c == Imm())
        Protect("MapTargets (O3)", [&] {
            g_p.halfBound = HalfTarget(g_p.eye, n, rtv, dsv);
            g_p.lateColorBound = g_p.part == PartTail && OnForwardColor(n, rtv);
        });
    if (g_ff.task && !t_internal && c == Imm())
        Protect("MapTargets (O3 focus)", [&] { FocusForwardBind(n, rtv, dsv); });
    // B9d mode 3: focus's velocity pass draws on the conservative copy of the forward depth (O3: outer's
    // CForwardRender outside its MVR part as without it).
    const auto velocity = [&] {
        if (!(g_fwdDepth == 3 && g_forwardOn && !t_internal && c == Imm() && dsv && n && rtv && rtv[0] &&
              (g_p.part == PartNone || (g_p.fwdT && g_p.part != PartMvr))))
            return false;
        ID3D11DepthStencilView* vel = nullptr;
        Protect("MapTargets (velocity)", [&] { vel = VelocityDsv(rtv[0], dsv); });
        if (vel) {
            for (UINT i = 0; i < n && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) rtvOut[i] = rtv[i];
            *dsvOut = vel;
            ++g_fs.velBinds;
            ++g_ftot.velBinds;
            ++g_testLive.velBinds;
            g_velBound.store(g_curFocus, std::memory_order_relaxed);  // B11: its draws go through VelocityDraw
            return true;
        }
        // In the corner layout outer's velocity pass draws on outer's conservative copy (its draws as they are).
        if (g_curFocus < 0 && AnyThisFrame(g_four_rightIn ? g_velRight : g_velOut) && Cfg().mvrOuterVelCons) {
            Protect("MapTargets (outer velocity)", [&] { vel = OuterVelocityDsv(rtv[0], dsv); });
            if (vel) {
                for (UINT i = 0; i < n && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) rtvOut[i] = rtv[i];
                *dsvOut = vel;
                ++g_fs.outerVelBinds;
                ++g_ftot.outerVelBinds;
                return true;
            }
        }
        return false;
    };
    if (velocity()) return true;
    const bool inMvr = g_p.part == PartMvr;
    if (g_four.watching && !t_internal && c == Imm()) FourGuard("a watched bind", [&] { FourLookBind(n, rtv, dsv); });
    if (t_internal || g_p.part == PartNone || c != Imm()) return false;
    bool ok = false;
    const auto map = [&] {
        Pass& p = g_p;
        if (p.part == PartTail) {
            if (p.fourTail) FourGuard("a bind of the tail", [&] { ok = FourTailBind(c, n, rtv, dsv, rtvOut, dsvOut); });
            if (!p.fwdT) NoteTail(n, rtv, dsv);  // O3: the rest of CForwardRender draws as the game's
            return;
        }
        // O3's GPU spans: the first bind's copies, then the MVR draws up to EndMvr.
        struct O3InSpan {
            int eye = -1;
            ~O3InSpan() {
                if (eye < 0) return;
                gpu::SpanEnd(eye ? gpu::O3InR : gpu::O3InL);
                if (g_p.fwdT && g_p.part == PartMvr) gpu::SpanBegin(eye ? gpu::O3MvrR : gpu::O3MvrL);
            }
        } o3In;
        if (p.part == PartWait) {
            // O3: only the eye's CPhase3Render color and depth start the MVR part
            if (p.fwdT && !FwdPairBound(p.eye, n, rtv, dsv)) return;
            if (p.fwdT) {
                o3In.eye = p.eye & 1;
                gpu::SpanBegin(o3In.eye ? gpu::O3InR : gpu::O3InL);
            }
            const ComPtr<ID3D11Resource> main = MainOf(n, rtv, dsv);
            if (!main || !StartAtFirst(c, main.Get(), n, rtv, dsv)) return;  // an unbind waits on; a refused start runs plain
        }
        if (!t_pass) return;
        if (p.fwdT && p.binds && !FwdPairBound(p.eye, n, rtv, dsv)) {  // O3: other targets end the MVR part
            bool any = dsv != nullptr;
            for (UINT i = 0; i < n && rtv; ++i) any |= rtv[i] != nullptr;
            if (any) {
                EndMvr(c, false);
                return;
            }
        }
        ++p.binds;
        if (p.fwdT) p.dsWritable = dsv && !DsvReadOnly(dsv);
        p.otherCand = false;  // the views it held are no longer bound
        bool any = dsv != nullptr, outer = dsv && OuterSize(dsv);
        unsigned mixed = 0;
        for (UINT i = 0; i < n && rtv; ++i)
            if (rtv[i]) {
                any = true;
                if (OuterSize(rtv[i]))
                    outer = true;
                else
                    ++mixed;
            }
        bool other = false;
        if (any && !outer) {
            if (!p.forward) {
                EndMvr(c, false);  // the masks: the G-buffer is done
                if (p.fourTail) FourGuard("a bind of the tail", [&] { ok = FourTailBind(c, n, rtv, dsv, rtvOut, dsvOut); });
                NoteTail(n, rtv, dsv);
                return;
            }
            UINT tw = 0, th = 0, cw = 0, ch = 0;
            const char* why = p.four && p.lt ? "" : OtherWhy(n, rtv, dsv, tw, th, cw, ch);
            if (p.four) {  // the game's views as they are where the views cannot; only a draw there ends them (FourBeforeDraw)
                if (!why) why = FourSize(c, tw, th, cw, ch);
                if (why) {
                    if (!p.paused) ++p.pauses;
                    p.paused = true;
                    p.otherWhy = why;
                    return;
                }
                p.paused = false;
                other = true;
                ++p.otherMaps;
                if (g_fd.overlay) {  // the copy goes back from texture to target
                    ID3D11ShaderResourceView* none = nullptr;
                    Internal in;
                    c->PSSetShaderResources(mvrps::kTexBase, 1, &none);
                    g_fd.overlay = g_fd.texOk = false;
                }
            } else if (!why && OtherMapped(n, rtv, dsv)) {  // view 1 drew them earlier in this pass: at once
                p.paused = false;
                p.other = other = true;
                OtherRows(c, tw, th, cw, ch);
            } else {
                // A target of another size: MVR pauses, the game's views go as they are; the first draw there maps them
                // when they qualify (SwitchOther).
                if (!p.paused) ++p.pauses;
                p.paused = true;
                p.otherCand = !why;
                p.otherWhy = why ? why : "";
                p.otherN = std::min<UINT>(n, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
                for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
                    p.otherRtv[i] = rtv && i < p.otherN ? rtv[i] : nullptr;
                p.otherDsv = dsv;
                if (p.other) {
                    p.other = false;
                    SetRows(c, 0, 0);
                }
                if (p.views != 1 && SetViews(c, 1)) p.views = 1;
                return;
            }
        } else if (any && p.other) {  // outer's targets again
            p.other = false;
            if (p.four)
                FourSize(c, 0, 0, 0, 0);
            else
                SetRows(c, 0, 0);
        }
        if (any && p.paused) {
            p.paused = false;
            // B20 K4: the corner layout again: the viewports the game set while paused at outer's size become the
            // slices' (a patched VS draws; MapViewports left them as they were).
            if (p.four) {  // FourViewports, at the next draw
            } else if (p.inst) {
                SetPassViewport(c, true);
            } else if (p.corner) {
                p.vpOuter = !p.vsPatched;
                if (p.vsPatched) SetPassViewport(c, true);
            }
        }
        if (!other) p.mixed += mixed;
        for (UINT i = 0; i < n && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            rtvOut[i] = rtv && rtv[i] ? ArrayRtv(c, rtv[i]) : nullptr;
        *dsvOut = dsv ? ArrayDsv(c, dsv) : nullptr;
        bool failed = dsv && !*dsvOut;
        for (UINT i = 0; i < n && rtv; ++i) failed |= rtv[i] && !rtvOut[i];
        if (failed) {  // a view without its copy: no MVR for the rest (view 1 would land in slice 0)
            if (p.four && p.live) FourStop("a forward target without a copy of four slices");
            EndMvr(c, false);
            return;
        }
        if (other) MarkOther(n, rtvOut, *dsvOut);
        p.vpCheck = true;  // B20 K5a: the clones' viewport fix runs again at a bind
        if (p.forward) {  // their content goes in before the next draw (a clear first makes it unneeded)
            for (UINT i = 0; i < n && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) MarkPending(rtvOut[i]);
            MarkPending(*dsvOut);
        }
        {
            // B12 step 5, B20 K5b: view 1's slice for the bound copies (all of them must agree).
            NvU32 want = 0;
            bool split = false;
            auto slice = [&](ID3D11View* v) {
                const int k = v ? CopyOfView(v) : -1;
                if (k < 0) return;
                const NvU32 s = SliceFor(g_copies[k]);
                split |= want && s != want;
                want = s;
            };
            for (UINT i = 0; i < n && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) slice(rtvOut[i]);
            slice(*dsvOut);
            if (split) PassFailed(p, "targets bound together with view 1 in different slices");
            if (want && want != p.viewSlice) {
                p.viewSlice = want;
                if (p.views != 1) SetViews(c, p.views);
            }
        }
        ok = true;
    };
    if (g_p.fwdT)  // O3's MVR part ends at a bind: a fault there costs O3 a frame, not MVR the session
        ProtectLive("MapTargets of outer's CForwardRender", map);
    else
        Protect("MapTargets", map);
    if (!ok && inMvr && g_p.part != PartMvr) ok = velocity();  // the bind that ended the MVR part may be the velocity pass's
    return ok;
}

// A clear before the first bind of a waiting pass starts the MVR part (its copies get the clear).
bool StartAtClear(ID3D11DeviceContext* c, ID3D11View* v) {
    if (g_p.part != PartWait || g_p.fwdT || t_internal || !v || c != Imm()) return false;
    bool started = false;
    Protect("StartAtClear", [&] {
        ComPtr<ID3D11Resource> main;
        v->GetResource(&main);
        started = StartAtFirst(c, main.Get());
    });
    return started;
}

// B9d: a clear of a target of another size in the live forward pass, for its focus clone at the end.
void RecordClear(ID3D11View* v, bool depth, const FLOAT* col, UINT flags, FLOAT d, UINT8 s) {
    if (!g_p.live || g_otherClears.size() >= 16) return;
    OtherClear oc;
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    oc.orig = g_cloneFn ? r.Get() : (ID3D11Resource*)clones::Original(r.Get());
    oc.res = r.Get();
    oc.depth = depth;
    if (depth)
        static_cast<ID3D11DepthStencilView*>(v)->GetDesc(&oc.dd);
    else
        static_cast<ID3D11RenderTargetView*>(v)->GetDesc(&oc.rd);
    if (col) memcpy(oc.col, col, sizeof(oc.col));
    oc.flags = flags;
    oc.d = d;
    oc.s = s;
    g_otherClears.push_back(oc);
}

// B12 step 5: a clear of a three-slice copy in the forward pass goes to slice 0 and to view 1's slice only; the third
// slice keeps the other eye's focus. `game`: the view the game clears (its own view of the array, or the copy's view of
// all slices that the pass read back from the bound state). Returns the view of slice 0 alone for the game's call (view
// 1's slice is cleared here), or null: clear `game` as it is.
ID3D11View* ClearOwnSlices(ID3D11DeviceContext* c, ID3D11View* m, ID3D11View* game, const FLOAT* col, UINT flags,
                           FLOAT d, UINT8 st) {
    const int k = CopyOfView(m);
    if (k < 0 || !(g_copies[k].native || g_copies[k].fslice) || g_copies[k].slices < 3 || !g_copies[k].arr)
        return nullptr;
    Copy& cp = g_copies[k];
    ComPtr<ID3D11Resource> gr;
    game->GetResource(&gr);
    // B20 K5b: the game clears outer's clone's view (the slices' descriptions from it: the same format)
    if (gr.Get() != (ID3D11Resource*)cp.arr.Get() && !(cp.fslice && gr.Get() == cp.orig)) return nullptr;
    const UINT slice = cp.base + SliceFor(cp);
    ID3D11View *one = nullptr, *zero = nullptr;
    if (!cp.depth) {
        D3D11_RENDER_TARGET_VIEW_DESC r1{}, r0{};
        static_cast<ID3D11RenderTargetView*>(game)->GetDesc(&r1);
        r0 = r1;
        if (!SliceDesc(r1, slice) || !SliceDesc(r0, cp.base)) return nullptr;
        one = CloneViewOf(cp.arr.Get(), 0, &r1, sizeof(r1));
        zero = CloneViewOf(cp.arr.Get(), 0, &r0, sizeof(r0));
    } else {
        D3D11_DEPTH_STENCIL_VIEW_DESC d1{}, d0{};
        static_cast<ID3D11DepthStencilView*>(game)->GetDesc(&d1);
        d0 = d1;
        if (!SliceDesc(d1, slice) || !SliceDesc(d0, cp.base)) return nullptr;
        one = CloneViewOf(cp.arr.Get(), 1, &d1, sizeof(d1));
        zero = CloneViewOf(cp.arr.Get(), 1, &d0, sizeof(d0));
    }
    if (!one || !zero) return nullptr;
    {
        Internal in;
        clones::RawScope raw;
        if (cp.depth)
            c->ClearDepthStencilView(static_cast<ID3D11DepthStencilView*>(one), flags, d, st);
        else
            c->ClearRenderTargetView(static_cast<ID3D11RenderTargetView*>(one), col);
    }
    ++g_p.sliceClears;
    return zero;
}

ID3D11RenderTargetView* MapClear(ID3D11DeviceContext* c, ID3D11RenderTargetView* v, const FLOAT col[4]) {
    if (g_map.on && !t_internal && c == Imm()) ++g_map.clears;
    if (g_keep.armed && v && c == Imm())
        Protect("ClearRenderTargetView (O3 keep)", [&] { KeepLose(KeepViewBits(v, false), KeepLostClear); });
    if (g_track && !t_internal && c == Imm()) NoteWritten(v);
    if (g_four.note && !t_internal && c == Imm()) FourGuard("a noted clear", [&] { FourNoteTarget(v); });
    StartAtClear(c, v);
    if (g_p.fourTail && g_p.part == PartTail && v && !t_internal && c == Imm())  // also while no mask is bound
        FourGuard("a clear of the tail", [&] { FourTailClear(c, v, col); });
    if (!InPass(c) || !v) return v;
    if (g_p.forward && !OuterSize(v) && !OtherCopyView(v)) {
        ++g_p.pausedClears;
        Protect("ClearRenderTargetView", [&] { RecordClear(v, false, col, 0, 0, 0); });
        return v;
    }
    ID3D11RenderTargetView* out = v;
    Protect("ClearRenderTargetView", [&] {
        ++g_p.clears;
        if (g_p.four) {
            out = static_cast<ID3D11RenderTargetView*>(FourClear(v, ArrayRtv));
            return;
        }
        if (ID3D11RenderTargetView* m = ArrayRtv(c, v)) {
            out = m;
            if (g_p.forward) FillCopy(c, m, true);  // B12: the clear covers both slices
            // B12 step 5, B20 K5b (the G-buffer pass too): not the other eye's slice
            if (ID3D11View* z = ClearOwnSlices(c, m, v, col, 0, 0, 0)) out = static_cast<ID3D11RenderTargetView*>(z);
        }
    });
    return out;
}

ID3D11DepthStencilView* MapClear(ID3D11DeviceContext* c, ID3D11DepthStencilView* v, UINT flags, FLOAT depth,
                                 UINT8 stencil) {
    if (g_map.on && !t_internal && c == Imm()) ++g_map.clears;
    if (g_keep.armed && v && c == Imm())
        Protect("ClearDepthStencilView (O3 keep)", [&] { KeepLose(KeepViewBits(v, true), KeepLostClear); });
    if (g_p.fwdT && g_p.part == PartMvr && v && InPass(c)) {  // O3: a clear of the pair's depth writes it
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        if (r.Get() == g_fwdPair[g_p.eye & 1][1]) g_p.depthWritten = true;
    }
    if (g_track && !t_internal && c == Imm()) NoteWritten(v);
    if (g_four.note && !t_internal && c == Imm()) FourGuard("a noted clear", [&] {
        FourNoteTarget(v);
        if (FourLitWatched()) FourLitClear(v);
    });
    StartAtClear(c, v);
    if (!InPass(c) || !v) return v;
    if (g_p.forward && !OuterSize(v) && !OtherCopyView(v)) {
        ++g_p.pausedClears;
        Protect("ClearDepthStencilView", [&] { RecordClear(v, true, nullptr, flags, depth, stencil); });
        return v;
    }
    ID3D11DepthStencilView* out = v;
    Protect("ClearDepthStencilView", [&] {
        ++g_p.clears;
        if (g_p.four) {
            out = static_cast<ID3D11DepthStencilView*>(FourClear(v, ArrayDsv));
            return;
        }
        if (ID3D11DepthStencilView* m = ArrayDsv(c, v)) {
            out = m;
            // First: a clear may cover only the depth or only the stencil (B12: one of all of it needs no copy-in).
            if (g_p.forward) {
                D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
                m->GetDesc(&dd);
                const bool hasStencil = dd.Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                                        dd.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
                FillCopy(c, m, (flags & D3D11_CLEAR_DEPTH) && (!hasStencil || (flags & D3D11_CLEAR_STENCIL)));
            }
            if (ID3D11View* z = ClearOwnSlices(c, m, v, nullptr, flags, depth, stencil))  // B12 step 5, B20 K5b
                out = static_cast<ID3D11DepthStencilView*>(z);
        }
    });
    return out;
}

bool BeforeDraw(ID3D11DeviceContext* c, const DrawCall* call) {
    if (c != Imm()) return false;
    if (g_keep.armed && (g_keep.colorMask | g_keep.depthMask)) [[unlikely]]
        Protect("Draw (O3 keep)", [&] { KeepDraw(c); });
    if (t_internal) return false;
    if (g_probe.on && !g_probe.done && g_g.dev) [[unlikely]]
        Protect("ProbeCamera", [&] { ProbeCamera(c); });
    if (g_map.on) [[unlikely]] {
        ++g_map.draws;
        if (g_map.detail) MapDetail(c);
        if (g_map.fwd) S1Protect("forward map draw", [&] { MapSegDraw(c); });
        if (g_s1Color && g_s1Frame.load(std::memory_order_relaxed)) {
            S1Protect("draw target", [&] {
                ID3D11RenderTargetView* rtv = nullptr;
                ID3D11DepthStencilView* dsv = nullptr;
                c->OMGetRenderTargets(1, &rtv, &dsv);
                if (rtv && OriginalOf(rtv) == g_s1Color) {
                    void* d = OriginalOf(dsv);
                    if (!g_map.postColor++)
                        g_map.postDsv = d;
                    else if (d != g_map.postDsv)
                        g_map.postDsvMixed = true;
                }
                if (rtv) rtv->Release();
                if (dsv) dsv->Release();
            });
        }
    }
    if (g_four.forward) {
        FourCountEffect();
        if (FourLitWatched()) [[unlikely]] FourGuard("the four views' counters", [&] { FourLitDraw(c); });
    }
    if (g_p.fwdT) [[unlikely]] {
        if (g_p.halfBound) ++g_p.halfDraws;
        if (g_p.lateColorBound) ++g_p.lateColorDraws;
        if (g_p.part == PartMvr && g_p.dsWritable && !g_p.depthWritten && t_pass)
            Protect("Draw (O3 depth)", [&] {
                ++g_p.dsChecks;
                g_p.depthWritten = DsWrites(c);
            });
    }
    if (g_ff.task) [[unlikely]] {
        g_ff.half += g_ff.onHalf;
        if (g_ff.onColor) ++(g_ff.seg == 1 ? g_ff.first : g_ff.late);
    }
    if (g_blur.task) [[unlikely]] ++g_blur.draws;
    if (g_p.part == PartTail) [[unlikely]] {
        ++g_p.tailDraws;
        if (g_p.lateBound) ++g_p.lateDraws;
    }
    if (g_four.watching && !g_p.four) [[unlikely]] FourGuard("a watched draw", [&] { FourLookDraw(c, call); });
    if (g_four.on)
        if (const int eye = FourChecks(); eye >= 0) [[unlikely]] FourGuard("the camera check", [&] { FourCameraCheck(c, eye); });
    if (!t_pass) return false;
    if (g_p.four) {
        FourBeforeDraw(c, call);
        if (g_p.four || !t_pass) return false;
    }
    if (g_p.forward) {
        hookprof::SubScope prof(hookprof::SForwardDraw);
        Protect("Draw", [&] {
            FlushPending(c, FillReason::Draw);
            ForwardDraw(c, call);
        });
        return false;
    }
    if (g_p.views == 2 && g_p.vpCheck) Protect("Draw", [&] { CheckPassViewport(c, "G-buffer"); });  // B20 K5a
    if (g_p.diag && !g_p.forward) Protect("Draw", [&] { DiagDraw(c, "G-buffer", -1); });
    if (g_gbufPsOn) {
        hookprof::SubScope prof(hookprof::SGbufDraw);
        Protect("Draw", [&] { GbufDraw(c); });
    }
    if (!g_shot.armed || g_p.eye != 0) return false;
    ++g_p.draws;
    if (g_p.views != 2) ++g_p.plainDraws;
    return false;
}

void AfterDraw(ID3D11DeviceContext*) {}

bool InLiveForward() { return t_pass && g_p.forward && g_p.live; }
int SecondViews() { return t_pass && g_p.four == 4 && !g_fourPlain ? 2 : 1; }
bool SecondViewNow(ID3D11DeviceContext* c, int k, SecondView& out, const char** why) {
    const Pass& p = g_p;
    if (!t_pass || t_internal || c != Imm() || !p.forward || !p.live || p.paused || p.other) return false;
    if (p.four == 4) {
        if (!g_g.keyRow) {
            *why = "no constant buffers for one of the four views";
            return false;
        }
        out = SecondView{};
        out.eye = k;
        out.slice = kFourSlice[2 + k];
        out.fw = p.fw;
        out.fh = p.fh;
        float j[2] = {};
        out.jitterKnown = FrameJitter(j);
        if (out.jitterKnown) memcpy(out.jitter, j, sizeof(j));
        out.instanced = true;
        out.view = 2 + k;
        return true;
    }
    if (p.views != 2 || !p.mFilled) {
        *why = "its shaders draw one view only";
        return false;
    }
    out.eye = p.eye;
    out.slice = p.viewSlice;
    out.fw = p.fw;
    out.fh = p.fh;
    out.jitterKnown = p.jitterKnown;
    memcpy(out.jitter, p.jit, sizeof(out.jitter));
    out.instanced = p.inst;
    return true;
}
void OneViewNow(ID3D11DeviceContext* c) {
    if (t_pass && g_p.four && g_p.views == 2 && c == Imm() && SetViews(c, 1)) g_p.views = 1;
}
void OneViewIntoSlice1(ID3D11DeviceContext*, int view) {
    if (!g_p.four || !g_fd.vsCb || !g_g.keyRow) return;
    Internal in;
    g_p.fourOne = view >= 0;
    FourOneShaders(Imm(), view < 0);
    if (view < 0) return o_vsCb(Imm(), mvrvs::kCbSlot, 1, &g_fd.vsCb);
    // A copy of the bound rows with another row 12: the magic value and the slices of views 1 to 3 (FourRows).
    uint32_t key[4] = {dxbc::kMvrVsMagic};
    key[view] = 1;
    ID3D11DeviceContext* c = Imm();
    c->UpdateSubresource(g_g.keyRow.Get(), 0, nullptr, key, 0, 0);
    c->CopyResource(g_g.keyRows.Get(), g_fd.vsCb);
    c->CopySubresourceRegion(g_g.keyRows.Get(), 0, 12 * 16, 0, 0, g_g.keyRow.Get(), 0, nullptr);
    o_vsCb(c, mvrvs::kCbSlot, 1, g_g.keyRows.GetAddressOf());
}
void SetTwoViews(ID3D11DeviceContext* c, bool on) {
    if (g_p.four) {
        ID3D11Buffer* cb = on ? g_fd.vsCb : nullptr;
        return o_vsCb(c, mvrvs::kCbSlot, 1, &cb);
    }
    if (g_p.inst) return;
    if (CornerKeyBound()) {  // as in FullScreen: a VS of the module is patched too, and slot 3 moves it into the corner
        ID3D11Buffer* cb = on ? g_g.rowsCb.Get() : nullptr;
        c->VSSetConstantBuffers(mvrvs::kCbSlot, 1, &cb);
    }
    SetViews(c, on ? 2 : 1);
}
bool OwnWork() { return t_internal; }
ID3D11PixelShader* GamePs(ID3D11PixelShader* ps) {
    const FourDraws& d = g_fd;
    return g_p.four && d.psKnown && ps && ps == d.psBound ? d.gamePs : ps;
}
OwnCalls::OwnCalls() : prev_(t_internal) { t_internal = true; }
OwnCalls::~OwnCalls() { t_internal = prev_; }

bool DrawViews(ID3D11DeviceContext* c, bool indexed, UINT count, UINT start, INT base) {
    if (g_p.four && FourPass(c)) {
        WithFour(c, [&](UINT views) {
            if (indexed)
                o_dii(c, count, views, start, base, 0);
            else
                o_di(c, count, views, start, 0);
        });
        return true;
    }
    if (!InstPass(c) || g_p.views != 2) return false;
    WithTwoViews(c, [&] {
        if (indexed)
            o_dii(c, count, 2, start, base, 0);
        else
            o_di(c, count, 2, start, 0);
    });
    return true;
}

// B11: the linear depth among the PS shader resources of the velocity pass's first draw (its camera motion pass reads
// it): an R32 float view of a plain w x h texture, or (B20 K5b: a G-buffer color as focus's slice of the engine's
// three-slice array; run 2 of 2026-11-16 found none) a view of one slice of such an array (`slice`). Null when none or
// more than one distinct one.
static ComPtr<ID3D11Texture2D> LinearDepthOfDraw(ID3D11DeviceContext* c, UINT w, UINT h, UINT& slice) {
    ID3D11ShaderResourceView* srv[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
    c->PSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, srv);
    ComPtr<ID3D11Texture2D> found;
    UINT foundSlice = 0;
    bool twice = false;
    for (ID3D11ShaderResourceView* v : srv) {
        if (!v) continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
        v->GetDesc(&vd);
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        ComPtr<ID3D11Texture2D> t;
        const bool plain = vd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D;
        const bool oneSlice = vd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY && vd.Texture2DArray.ArraySize == 1;
        if (vd.Format == DXGI_FORMAT_R32_FLOAT && (plain || oneSlice) && r && SUCCEEDED(r.As(&t))) {
            D3D11_TEXTURE2D_DESC d{};
            t->GetDesc(&d);
            const UINT s = oneSlice ? vd.Texture2DArray.FirstArraySlice : 0;
            if (d.Width == w && d.Height == h && (plain ? d.ArraySize == 1 : s < d.ArraySize) && d.MipLevels == 1 &&
                d.SampleDesc.Count == 1) {
                if (found && (found.Get() != t.Get() || foundSlice != s)) twice = true;
                found = t;
                foundSlice = s;
            }
        }
        v->Release();
    }
    slice = foundSlice;
    return twice ? nullptr : found;
}

// B11: a draw while the eye's velocity pass is bound. The first one of the frame decides: the fill source writes the
// vectors into the bound target (then this and the pass's later draws are dropped) or the pass draws as before.
static bool VelocityDraw(ID3D11DeviceContext* c, int e) {
    VelSkip& v = g_velSkip[e];
    if (v.frame != g_frame) {
        v.frame = g_frame;
        v.state = VelUndecided;
    }
    if (v.state == VelUndecided) {
        v.state = VelDraws;
        const char* why = nullptr;
        if (!g_velSkipOn) {
            why = "";  // off: no reason line
        } else if (!g_velFill) {
            why = "no fill source";
        } else {
            ComPtr<ID3D11RenderTargetView> rtv;
            c->OMGetRenderTargets(1, &rtv, nullptr);
            ComPtr<ID3D11Resource> r;
            if (rtv) rtv->GetResource(&r);
            ComPtr<ID3D11Texture2D> target;
            if (r) r.As(&target);
            if (!target) {
                why = "no velocity target bound";
            } else {
                D3D11_TEXTURE2D_DESC td{};
                target->GetDesc(&td);
                UINT slice = 0;
                const ComPtr<ID3D11Texture2D> depth = LinearDepthOfDraw(c, td.Width, td.Height, slice);
                if (!depth) {
                    why = "no linear depth (R32 at the target's size) at the pass's first draw";
                } else {
                    Internal in;
                    if (g_velFill(c, e, depth.Get(), slice, target.Get(), &why)) v.state = VelFilled;
                }
            }
        }
        if (v.state == VelFilled) {
            ++g_fs.velFilled[e];
            ++g_ftot.velFilled[e];
            ++g_testLive.velFilled;
        } else {
            ++g_fs.velDrawn[e];
            ++g_ftot.velDrawn[e];
            ++g_testLive.velDrawn;
            if (why && *why) {
                char b[200];
                snprintf(b, sizeof(b), "%s %s", kEye[e], why);
                AddReason(g_fs.velReasons, b);
                AddReason(g_ftot.velReasons, b);
            }
        }
    }
    if (v.state != VelFilled) return false;
    ++g_fs.velSkippedDraws;
    ++g_ftot.velSkippedDraws;
    ++g_testLive.velSkippedDraws;
    return true;
}

bool SkipDraw(ID3D11DeviceContext* c) {
    const int e = g_velBound.load(std::memory_order_relaxed);
    const int lt = g_ltWatch.load(std::memory_order_relaxed);
    if ((e < 0 && lt < 0) || t_internal || c != Imm()) return false;
    bool skip = false;
    if (e >= 0 && e <= 1) Protect("SkipDraw", [&] { skip = VelocityDraw(c, e); });
    if (!skip && lt >= 0) Protect("SkipDraw", [&] { LiveTrackDraw(c); });  // B19
    return skip;
}

void SetVelocityFill(VelocityFillFn fn) { g_velFill = fn; }
void SetVelocitySkip(bool on) { g_velSkipOn = on; }
bool GetVelocitySkip() { return g_velSkipOn; }

bool VelocityFilled(int eye, bool previous) {
    if (eye < 0 || eye > 1 || !g_velSkipOn || !g_velFill) return false;
    const VelSkip& v = g_velSkip[eye];
    return v.state == VelFilled && v.frame == (previous ? g_frame - 1 : g_frame);
}

const char* VelocityFillWhy() {
    if (!g_velSkipOn) return "mvr_velocity_skip off";
    if (!g_velFill) return "no fill source";
    if (!g_forwardOn) return "MVR live forward off";
    if (g_fwdDepth != 3) return "forward depth mode not 3 (the velocity pass is not bound for the fill)";
    return nullptr;
}

void SetGbufferPs(bool on) { g_gbufPsOn = on; }
void SetBindSkip(bool on) { g_texSkipOn = on; }
bool GetBindSkip() { return g_texSkipOn; }
void TestStateCheck(unsigned long long& checks, unsigned long long& mismatches) {
    checks = g_trkTot.checks + g_trk.checks;
    mismatches = g_trkTot.misPs + g_trkTot.misCb + g_trkTot.misSrv + g_trk.misPs + g_trk.misCb + g_trk.misSrv;
}
void SetStateTrack(int mode) {
    if (mode == g_trackMode) return;
    g_trackMode = mode;
    NewStateEpoch();
    Log("MVR: draws take the PS state %s (O1 step 3, mvr_state_track %d)",
        mode == 0 ? "from PS*Get*" : mode == 1 ? "from the hooks" : "from the hooks, checked against PS*Get*", mode);
}
int GetStateTrack() { return g_trackMode; }
bool GetGbufferPs() { return g_gbufPsOn; }
void SetDirectExtract(bool on) { g_directOn = on; }
bool GetDirectExtract() { return g_directOn; }
void SetNativeTargets(bool on) {
    // The views found for the game's views point to copies of the other mode: found again (CopyFor) at their next bind.
    if (on != g_nativeOn) g_views.clear();
    g_nativeOn = on;
}
bool GetNativeTargets() { return g_nativeOn; }

std::string Describe() {
    if (!g_installed) return "MVR G-buffer off";
    char buf[256];
    snprintf(buf, sizeof(buf),
             "MVR G-buffer %s (focus pass from outer: L %llu, R %llu of %llu frames; forward from outer: L %llu, R %llu)",
             g_dead         ? "STOPPED"
             : !On()        ? "off (hooks)"
             : g_slotOff    ? "off (a game shader on its slots)"
             : g_enabled    ? "on"
                            : "off (hotkey)",
             (unsigned long long)g_tot.skipped[0], (unsigned long long)g_tot.skipped[1],
             (unsigned long long)g_tot.frames, (unsigned long long)g_ftot.skipped[0],
             (unsigned long long)g_ftot.skipped[1]);
    return buf;
}

void LogStats(bool totals) {
    if (!g_installed) return;
    Stats& s = totals ? g_tot : g_st;
    if (!s.frames) return;
    std::string rs;
    for (const Reason& r : s.reasons) {
        char b[200];
        snprintf(b, sizeof(b), "%s%s %llu", rs.empty() ? "" : "; ", r.text.c_str(), (unsigned long long)r.n);
        rs += b;
    }
    auto ms = [&](int e) { return s.passes[e] ? s.passMs[e] / s.passes[e] : 0.0; };
    Log("MVR G-buffer%s (%llu frames): outer passes L %llu / R %llu (no stash %llu / %llu), CPU per pass L %.3f / R "
        "%.3f ms, started at the first bind %llu (after %llu other binds); focus choice changes L %llu / R %llu; own pass with outer's on top (diagnosis modes) L %llu / R %llu; focus G-buffer from outer L %llu / R %llu, own pass L %llu / R %llu%s%s%s; fills %llu (failed %llu), "
        "masks %llu; jitter moved in %llu passes (unknown %llu); unpatched VS sets %llu, slot 3 rebinds %llu (game "
        "buffers %llu), mixed binds %llu, late binds %llu (draws after them %llu), map failures %llu, SetMultiViewMode failures %llu; "
        "patched PS with view 1's rows (mvr_gbuffer_ps %s) %llu draws, kept as before (screen textures) %llu, live "
        "track maps from outer %llu (failed %llu); slice 1 straight into focus's clones (mvr_direct_extract %s) L %llu "
        "/ R %llu targets (of them read in their slice, mvr_gbuffer_slices %s, L %llu / R %llu), through the stash L "
        "%llu / R %llu, direct writes failed %llu; the game's own two-slice "
        "arrays (mvr_native_targets %s) G-buffer %llu / forward %llu targets, copied in and back G-buffer %llu / "
        "forward %llu; corner layout (B20, outer %u x %u, focus %u x %u, game %u x %u) L %llu / R %llu passes, "
        "viewports of other sizes %llu, set to the slices' before a draw G-buffer %llu / forward %llu; at DLSS SR's "
        "render sizes (outer %u x %u, focus %u x %u) L %llu / R %llu passes",
        totals ? " (session)" : "", (unsigned long long)s.frames, (unsigned long long)s.passes[0],
        (unsigned long long)s.passes[1], (unsigned long long)s.passFailed[0], (unsigned long long)s.passFailed[1],
        ms(0), ms(1), (unsigned long long)s.lateStarts, (unsigned long long)s.waitBinds,
        (unsigned long long)s.switches[0], (unsigned long long)s.switches[1],
        (unsigned long long)s.overwrites[0], (unsigned long long)s.overwrites[1],
        (unsigned long long)s.skipped[0], (unsigned long long)s.skipped[1],
        (unsigned long long)s.own[0], (unsigned long long)s.own[1], rs.empty() ? "" : " (", rs.c_str(),
        rs.empty() ? "" : ")", (unsigned long long)s.fills, (unsigned long long)s.fillFailures,
        (unsigned long long)s.masks, (unsigned long long)s.jitterKnown, (unsigned long long)s.jitterUnknown,
        (unsigned long long)s.plainSets, (unsigned long long)s.cbRebinds, (unsigned long long)s.cbGame,
        (unsigned long long)s.mixed, (unsigned long long)s.lateBinds, (unsigned long long)s.lateDraws,
        (unsigned long long)s.mapFailures,
        (unsigned long long)s.viewsFailures, g_gbufPsOn ? "on" : "off", (unsigned long long)s.gbufPsDraws,
        (unsigned long long)s.gbufPsKept, (unsigned long long)s.liveTracks, (unsigned long long)s.liveTrackFails,
        g_directOn ? "on" : "off", (unsigned long long)s.direct[0], (unsigned long long)s.direct[1],
        g_gbufSlices ? "on" : "off", (unsigned long long)s.sliceDirect[0], (unsigned long long)s.sliceDirect[1],
        (unsigned long long)s.viaStash[0], (unsigned long long)s.viaStash[1], (unsigned long long)s.directFails,
        g_nativeOn ? "on" : "off", (unsigned long long)s.nativeT[0], (unsigned long long)s.nativeT[1],
        (unsigned long long)s.copiedT[0], (unsigned long long)s.copiedT[1],
        g_sz.ow, g_sz.oh, g_sz.fw, g_sz.fh, g_sz.gw, g_sz.gh, (unsigned long long)s.corner[0],
        (unsigned long long)s.corner[1], (unsigned long long)s.oddViewports, (unsigned long long)s.vpFixes[0],
        (unsigned long long)s.vpFixes[1], g_scene.ow, g_scene.oh, g_scene.fw,
        g_scene.fh, (unsigned long long)s.sr[0], (unsigned long long)s.sr[1]);
    if (s.instPasses[0] || s.instPasses[1])
        Log("MVR instancing%s: G-buffer %llu / forward %llu passes; draws with both views %llu / %llu (with a doubled "
            "input layout %llu / %llu), one view with instances of their own %llu / %llu, indirect without view 1 %llu / "
            "%llu",
            totals ? " (session)" : "", (unsigned long long)s.instPasses[0], (unsigned long long)s.instPasses[1],
            (unsigned long long)s.viewDraws[0], (unsigned long long)s.viewDraws[1], (unsigned long long)s.twinDraws[0],
            (unsigned long long)s.twinDraws[1], (unsigned long long)s.keyOffDraws[0],
            (unsigned long long)s.keyOffDraws[1], (unsigned long long)s.lostDraws[0],
            (unsigned long long)s.lostDraws[1]);
    if (g_early || s.earlyRuns[0] || s.earlyRuns[1] || !s.earlyReasons.empty()) {
        std::string er;
        for (const Reason& r : s.earlyReasons) {
            char b[200];
            snprintf(b, sizeof(b), "%s%s %llu", er.empty() ? "" : "; ", r.text.c_str(), (unsigned long long)r.n);
            er += b;
        }
        auto ems = [&](int e) { return s.earlyRuns[e] ? s.earlyMs[e] / s.earlyRuns[e] : 0.0; };
        Log("MVR early SSAO and lights%s (%llu frames, %s): runs in outer's group L %llu / R %llu, CPU per run L %.3f / "
            "R %.3f ms, engine faults %llu; focus tasks skipped L %llu / R %llu; waits for the recording workers %llu "
            "(non-zero %llu, avg %.3f, max %.3f ms)%s%s%s",
            totals ? " (session)" : "", (unsigned long long)s.frames, EarlyName(g_early),
            (unsigned long long)s.earlyRuns[0], (unsigned long long)s.earlyRuns[1], ems(0), ems(1),
            (unsigned long long)s.earlyFaults, (unsigned long long)s.earlySkipped[0],
            (unsigned long long)s.earlySkipped[1], (unsigned long long)s.earlyWaits, (unsigned long long)s.earlyWaited,
            s.earlyWaits ? s.earlyWaitMs / s.earlyWaits : 0.0, s.earlyWaitMax, er.empty() ? "" : "; not run: ",
            er.c_str(), "");
    }
    FwdStats& f = totals ? g_ftot : g_fs;
    if (g_forwardOn || f.passes[0] || f.passes[1] || !f.reasons.empty()) {
        std::string fr;
        for (const Reason& r : f.reasons) {
            char b[240];
            snprintf(b, sizeof(b), "%s%s %llu", fr.empty() ? "" : "; ", r.text.c_str(), (unsigned long long)r.n);
            fr += b;
        }
        auto fms = [&](int e) { return f.passes[e] ? f.ms[e] / f.passes[e] : 0.0; };
        std::string vr;
        for (const Reason& r : f.velReasons) {
            char b[240];
            snprintf(b, sizeof(b), "%s%s %llu", vr.empty() ? "" : "; ", r.text.c_str(), (unsigned long long)r.n);
            vr += b;
        }
        size_t twins = 0;
        for (ID3D11Resource* o : g_twinOrigs) twins += !g_cloneFn && clones::HasTwin(o);
        Log("MVR forward%s (%llu frames, %s, depth %d): outer passes L %llu / R %llu (into focus's clones L %llu / R %llu), "
            "task CPU per pass L %.3f / R %.3f ms, draws per pass %.0f; focus forward skipped L %llu / R %llu (builds "
            "%llu / %llu), own L %llu / R %llu; focus clones written from outer %zu, with focus R's twin %zu; "
            "other-size clears repeated %llu (shared "
            "%llu); velocity pass binds on the conservative depth %llu (outer's in the corner layout: copies %llu, binds "
            "%llu, mvr_outer_vel_cons %s); velocity passes with outer's vectors and no draws "
            "(mvr_velocity_skip %s) L %llu / R %llu, draws skipped %llu, passes drawn L %llu / R %llu%s%s; live track "
            "maps from outer %llu (failed %llu); targets: copied in from focus's clones %llu, cleared first (no copy-in) "
            "%llu, multisampled (per-sample copies) %llu, multisampled colors without copy-in after a depth clear "
            "(mvr_ms_color_skip %s) %llu, read by focus in their slice (B12 step 5, mvr_ms_slices %s) L %llu / R %llu "
            "with %llu clears of only their own slices; fallback MSAA focus depth clears %llu; "
            "targets of another size with two views (mvr_forward_other %s): "
            "passes L %llu / R %llu, draws %llu, into focus's clones %llu%s%s",
            totals ? " (session)" : "", (unsigned long long)s.frames, g_forwardOn ? "on" : "off", g_fwdDepth,
            (unsigned long long)f.passes[0], (unsigned long long)f.passes[1], (unsigned long long)f.ok[0],
            (unsigned long long)f.ok[1], fms(0), fms(1),
            f.passes[0] + f.passes[1] ? (double)f.draws / (f.passes[0] + f.passes[1]) : 0.0,
            (unsigned long long)f.skipped[0], (unsigned long long)f.skipped[1], (unsigned long long)f.buildSkipped[0],
            (unsigned long long)f.buildSkipped[1], (unsigned long long)f.own[0], (unsigned long long)f.own[1],
            g_twinOrigs.size(), twins, (unsigned long long)f.otherClears,
            (unsigned long long)f.otherClearMisses, (unsigned long long)f.velBinds,
            (unsigned long long)f.outerVelCopies, (unsigned long long)f.outerVelBinds,
            Cfg().mvrOuterVelCons ? "on" : "off", g_velSkipOn ? "on" : "off",
            (unsigned long long)f.velFilled[0], (unsigned long long)f.velFilled[1],
            (unsigned long long)f.velSkippedDraws, (unsigned long long)f.velDrawn[0], (unsigned long long)f.velDrawn[1],
            vr.empty() ? "" : " (", vr.empty() ? "" : (vr + ")").c_str(), (unsigned long long)f.liveTracks,
            (unsigned long long)f.liveTrackFails, (unsigned long long)f.copyIns, (unsigned long long)f.clearFills,
            (unsigned long long)f.msTargets, g_msColorSkip ? "on" : "off", (unsigned long long)f.colorSkips,
            g_msSlices ? "on" : "off", (unsigned long long)f.sliceTargets[0], (unsigned long long)f.sliceTargets[1],
            (unsigned long long)f.sliceClears, (unsigned long long)f.focusDepthClears,
            g_fwdOther ? "on" : "off", (unsigned long long)f.otherPasses[0],
            (unsigned long long)f.otherPasses[1], (unsigned long long)f.otherDraws,
            (unsigned long long)f.otherTargets, fr.empty() ? "" : "; not from outer: ", fr.c_str());
    }
    LtStats& l = totals ? g_ltot : g_lts;
    if (g_ltRenderVt && (g_ltOn || l.skipped[0] || l.skipped[1] || l.reads)) {
        std::string lr;
        for (const Reason& r : l.reasons) {
            char b[240];
            snprintf(b, sizeof(b), "%s%s %llu", lr.empty() ? "" : "; ", r.text.c_str(), (unsigned long long)r.n);
            lr += b;
        }
        Log("MVR live track%s (%llu frames, mvr_livetrack_skip %s%s): focus's CLiveTrackRender skipped L %llu / R %llu "
            "(its build L %llu / R %llu), drawn L %llu / R %llu; draws checked in the groups without their map %llu, "
            "with a pixel shader that reads it %llu%s%s",
            totals ? " (session)" : "", (unsigned long long)s.frames, g_ltOn ? "on" : "off",
            g_ltStopped ? ", STOPPED" : "", (unsigned long long)l.skipped[0], (unsigned long long)l.skipped[1],
            (unsigned long long)l.builds[0], (unsigned long long)l.builds[1], (unsigned long long)l.ran[0],
            (unsigned long long)l.ran[1], (unsigned long long)l.checked, (unsigned long long)l.reads,
            lr.empty() ? "" : "; drawn because: ", lr.c_str());
    }
    if (g_ltRenderVt && (g_ltEarlyOn || l.earlyRuns[0] || l.earlyRuns[1] || l.earlyUsed[0] || l.earlyUsed[1])) {
        auto list = [](const std::vector<Reason>& v) {
            std::string t;
            for (const Reason& r : v) {
                char b[240];
                snprintf(b, sizeof(b), "%s%s %llu", t.empty() ? "" : "; ", r.text.c_str(), (unsigned long long)r.n);
                t += b;
            }
            return t;
        };
        const std::string er = list(l.earlyReasons), em = list(l.earlyMissed), mr = list(l.mvrReasons);
        auto runMs = [&](int e) { return l.earlyRuns[e] ? l.earlyMs[e] / l.earlyRuns[e] : 0.0; };
        auto mvrMs = [&](int e) { return l.mvrPasses[e] ? l.mvrMs[e] / l.mvrPasses[e] : 0.0; };
        const uint64_t mp = l.mvrPasses[0] + l.mvrPasses[1];
        auto per = [&](uint64_t v) { return mp ? (double)v / (double)mp : 0.0; };
        if (g_ltMvr || mp)
            Log("MVR live track MVR%s (%llu frames, mvr_livetrack_mvr %s): outer's CLiveTrackRender with focus's map "
                "as view 1 L %llu / R %llu, into focus's clones L %llu / R %llu, CPU per pass L %.3f / R %.3f ms; per "
                "pass: draws %.1f (patched PS %.1f, one view %.1f), targets on the game's three-slice arrays %.1f, "
                "copied in %.1f, cleared first %.1f, back %.1f, depths not copied out %.1f; passes with outer's jitter "
                "in view 1 %llu; view 1's jitter against the eye's G-buffer pass: the same L %llu / R %llu, different L "
                "%llu / R %llu (max %.4f); compare shots %llu%s%s",
                totals ? " (session)" : "", (unsigned long long)s.frames, LiveTrackMvrName(g_ltMvr),
                (unsigned long long)l.mvrPasses[0], (unsigned long long)l.mvrPasses[1], (unsigned long long)l.mvrOk[0],
                (unsigned long long)l.mvrOk[1], mvrMs(0), mvrMs(1), per(l.mvrDraws), per(l.mvrPsPatched),
                per(l.mvrPlain), per(l.mvrSlices), per(l.mvrCopyIns), per(l.mvrClearFills), per(l.mvrCopiedBack),
                per(l.mvrDepths),
                (unsigned long long)l.mvrJitterUnknown, (unsigned long long)l.jitSame[0],
                (unsigned long long)l.jitSame[1], (unsigned long long)l.jitDiff[0], (unsigned long long)l.jitDiff[1],
                l.jitMax, (unsigned long long)g_ltCmp.shots, mr.empty() ? "" : "; not with MVR: ", mr.c_str());
        Log("MVR live track early%s (%llu frames, mvr_livetrack_early %s): focus's map drawn in outer's group L %llu / R "
            "%llu, CPU per run L %.3f / R %.3f ms, engine faults %llu; view 1 read it in passes L %llu / R %llu, outer's "
            "window L %llu / R %llu%s%s%s%s",
            totals ? " (session)" : "", (unsigned long long)s.frames, g_ltEarlyOn ? "on" : "off",
            (unsigned long long)l.earlyRuns[0], (unsigned long long)l.earlyRuns[1], runMs(0), runMs(1),
            (unsigned long long)l.earlyFaults, (unsigned long long)l.earlyUsed[0], (unsigned long long)l.earlyUsed[1],
            (unsigned long long)l.windowUsed[0], (unsigned long long)l.windowUsed[1], er.empty() ? "" : "; not run: ",
            er.c_str(), em.empty() ? "" : "; not read after a run: ", em.c_str());
    }
    {
        const FwdTStats& ft = totals ? g_ttot : g_ts;
        std::string r;
        for (const Reason& x : ft.reasons) r += (r.empty() ? "" : ", ") + x.text + " " + std::to_string(x.n);
        auto passMs = [&](int e) { return ft.passes[e] ? ft.ms[e] / (double)ft.passes[e] : 0.0; };
        const unsigned long long ok = ft.ok[0] + ft.ok[1];
        const unsigned long long ran = ft.ok[0] + ft.ok[1] + ft.lowRes;  // the passes with an MVR part
        auto perRan = [&](unsigned long long v) { return ran ? (double)v / (double)ran : 0.0; };
        if (g_fwdT || ft.passes[0] || ft.passes[1])
            Log("MVR forward transparent%s (O3, %llu frames, mvr_forward_transparent %d): outer's CForwardRender L %llu "
                "/ R %llu, focus's transparent objects into its clones L %llu / R %llu, CPU per pass L %.3f / R %.3f ms, "
                "draws with two views per pass %.1f, per pass ran: targets on the game's arrays %.1f, in focus's slice "
                "%.1f, copied in %.1f, cleared first %.1f, copied back %.1f; low-resolution objects %llu; focus groups with an empty queue L "
                "%llu / R %llu, without culling L %llu / R %llu%s%s",
                totals ? " (session)" : "", (unsigned long long)s.frames, g_fwdT, (unsigned long long)ft.passes[0],
                (unsigned long long)ft.passes[1], (unsigned long long)ft.ok[0], (unsigned long long)ft.ok[1],
                passMs(0), passMs(1), ok ? (double)ft.draws / (double)ok : 0.0, perRan(ft.native), perRan(ft.slices),
                perRan(ft.copyIns), perRan(ft.clearFills), perRan(ft.copiedBack), (unsigned long long)ft.lowRes,
                (unsigned long long)ft.focusEmptied[0], (unsigned long long)ft.focusEmptied[1],
                (unsigned long long)ft.cullSkipped[0], (unsigned long long)ft.cullSkipped[1],
                r.empty() ? "" : "; not from outer: ", r.c_str());
        if (g_fwdT || ft.late[0].outer || ft.late[1].outer) {
            auto per = [](unsigned long long v, unsigned long long n) { return n ? (double)v / (double)n : 0.0; };
            const FwdTStats::Late &a = ft.late[0], &b = ft.late[1];
            Log("MVR forward transparent late objects%s (O3, mvr_forward_transparent_late %d): kept in focus's queue %llu "
                "(low-resolution %llu); draws per CForwardRender, outer / focus: without low-resolution objects (%llu / "
                "%llu) forward color after the first segment %.2f / %.2f, low-resolution target %.2f / %.2f, focus's first "
                "segment %.2f; with them (%llu / %llu) %.2f / %.2f, %.2f / %.2f, %.2f",
                totals ? " (session)" : "", (int)g_fwdTLate, ft.lateKept, ft.lateLow, a.outer, a.focus,
                per(a.outerColor, a.outer), per(a.color, a.focus), per(a.outerHalf, a.outer), per(a.half, a.focus),
                per(a.first, a.focus), b.outer, b.focus, per(b.outerColor, b.outer), per(b.color, b.focus),
                per(b.outerHalf, b.outer), per(b.half, b.focus), per(b.first, b.focus));
        }
        if (ft.blurFrames[0] || ft.blurFrames[1]) {
            auto per = [&](const unsigned long long* v, int e) {
                return ft.blurFrames[e] ? (double)v[e] / (double)ft.blurFrames[e] : 0.0;
            };
            Log("MVR forward transparent CPostForwardBlurRender%s (O3 frames, L %llu / R %llu): draws per pass, outer / focus: L "
                "%.1f / %.1f, R %.1f / %.1f",
                totals ? " (session)" : "", ft.blurFrames[0], ft.blurFrames[1], per(ft.blurOuter, 0), per(ft.blurFocus, 0),
                per(ft.blurOuter, 1), per(ft.blurFocus, 1));
        }
        const KeepStats& ks = totals ? g_kstot : g_ks;
        if (g_fwdT == 2 || ks.armed)
            Log("MVR forward transparent copies%s (O3, mode 2 keeps them): CPhase3Render's copies kept %llu, used by "
                "CForwardRender %llu, lost to a draw %llu (with depth or stencil writes %llu), a clear %llu, a copy %llu, "
                "another pass %llu; per pass ran: copy-ins skipped %.1f, depth back skipped %.1f, into focus's clone "
                "skipped %.1f, depth-stencil states checked %.1f; passes whose objects wrote depth or stencil %llu",
                totals ? " (session)" : "", (unsigned long long)ks.armed, (unsigned long long)ks.used,
                (unsigned long long)ks.lost[KeepLostDraw], (unsigned long long)ks.dsWrites,
                (unsigned long long)ks.lost[KeepLostClear], (unsigned long long)ks.lost[KeepLostCopy],
                (unsigned long long)ks.lost[KeepLostPass], perRan(ft.kept), perRan(ft.backSkips), perRan(ft.outSkips),
                perRan(ft.dsChecks), (unsigned long long)ft.depthWritten);
    }
    if (const FourStats& v = totals ? g_four.tot : g_four.st; g_four.on || v.ran) {
        std::string why;
        for (const Reason& r : v.reasons) {
            char b[240];
            snprintf(b, sizeof(b), "%s%s %llu", why.empty() ? "" : "; ", r.text.c_str(), (unsigned long long)r.n);
            why += b;
        }
        const auto per = [](double sum, uint64_t n) { return n ? sum / (double)n : 0.0; };
        if (g_four.observe) {
            Log("MVR four views%s (mvr_four_views %d, only watched): %llu of %llu frames could come from outer L's passes, %llu not%s%s%s; %s",
                totals ? " (session)" : "", GetFourViews(), (unsigned long long)v.would, (unsigned long long)v.frames,
                (unsigned long long)(v.frames - v.would), why.empty() ? "" : " (", why.c_str(), why.empty() ? "" : ")",
                fourviews::Describe().c_str());
        } else {
        Log("MVR four views%s (mvr_four_views %s): outer R from outer L's passes in %llu of %llu frames, its own passes in %llu%s%s%s; "
            "passes left with the old way in the middle %llu; per frame: draws with every view %.0f, live track draws %.0f, mask "
            "draws %.1f, sun draws per eye %.1f; CPU: outer L's G-buffer pass %.3f ms (%.3f without outer R), its live track pass "
            "%.3f, outer R's images into its targets %.3f; %s",
            totals ? " (session)" : "", g_four.on ? "on" : "off", (unsigned long long)v.ran, (unsigned long long)v.frames,
            (unsigned long long)(v.frames - v.ran), why.empty() ? "" : " (", why.c_str(), why.empty() ? "" : ")",
            (unsigned long long)v.falls, per((double)v.draws, v.ran), per((double)v.ltDraws, v.ran), per((double)v.tailDraws, v.ran),
            per((double)v.sunDraws, v.ran), per(v.passMs, v.ran), per(v.oldMs, v.oldPasses), per(v.ltMs, v.ran), per(v.giveMs, v.ran),
            fourviews::Describe().c_str());
        }
        if (!g_four.observe) {
            std::string not_;
            for (const Reason& r : g_pairs.reasons) not_ += (not_.empty() ? " (" : "; ") + r.text + " " + std::to_string(r.n);
            Log("MVR four views%s, focus by NVIDIA Multi-View Rendering (mvr_four_mvr %s%s%s): draws per frame %.0f, by four instances in such "
                "passes %.1f%s%s",
                totals ? " (session)" : "", g_pairs.on ? "on" : "off", g_pairs.on && PairsWhy() ? ", not used: " : "",
                g_pairs.on && PairsWhy() ? PairsWhy() : "", per((double)v.pairDraws, v.ran), per((double)v.pairNot, v.ran),
                not_.c_str(), not_.empty() ? "" : ")");
        }
        if (g_four.forward || v.lit) {
            std::string fwhy;
            for (const Reason& r : v.fwdReasons)
                fwhy += (fwhy.empty() ? "" : "; ") + r.text + " " + std::to_string(r.n);
            if (!fwhy.empty()) fwhy = " (" + fwhy + ")";
            if (g_four.observe)
                Log("MVR four views%s, forward pass (mvr_four_views 4, only watched): %llu of %llu frames could draw every view, %llu not%s",
                    totals ? " (session)" : "", (unsigned long long)v.fwdWould, (unsigned long long)v.frames,
                    (unsigned long long)(v.frames - v.fwdWould), fwhy.c_str());
            else
                Log("MVR four views%s, forward pass (mvr_four_views 3): outer R from outer L's pass in %llu of %llu frames, its own pass in "
                    "%llu%s; outer R's early SSAO and lights in %llu frames, given back to its group in %llu; per frame: draws with every "
                    "view %.0f; CPU: the pass %.3f ms, outer R's early SSAO and lights %.3f",
                    totals ? " (session)" : "", (unsigned long long)v.fwd, (unsigned long long)v.frames,
                    (unsigned long long)(v.frames - std::min(v.fwd, v.frames)), fwhy.c_str(), (unsigned long long)v.lit,
                    (unsigned long long)v.litGiven, per((double)v.fwdDraws, v.fwd), per(v.fwdMs, v.fwd), per(v.litMs, v.lit));
            const auto& e = v.effects;
            Log("MVR four views%s, what the forward pass takes for granted: SSAO and lights of outer L in %llu frames, %llu draws, %llu with a "
                "writable G-buffer depth, %llu that write it (must be 0); draws of rays / flare / screen dirt inside CPhase3Render: outer L "
                "%llu / %llu / %llu, outer R %llu / %llu / %llu (must be 0), outside it: outer L %llu / %llu / %llu, outer R %llu / %llu / %llu",
                totals ? " (session)" : "", (unsigned long long)v.litSeen, (unsigned long long)v.litDraws, (unsigned long long)v.litDepth,
                (unsigned long long)v.litWrites, (unsigned long long)e[0][1][0], (unsigned long long)e[0][1][1],
                (unsigned long long)e[0][1][2], (unsigned long long)e[1][1][0], (unsigned long long)e[1][1][1],
                (unsigned long long)e[1][1][2], (unsigned long long)e[0][0][0], (unsigned long long)e[0][0][1],
                (unsigned long long)e[0][0][2], (unsigned long long)e[1][0][0], (unsigned long long)e[1][0][1],
                (unsigned long long)e[1][0][2]);
        }
        for (FourBlock& b : g_four.blocks) {
            if (!totals && b.n == b.shown) continue;
            b.shown = b.n;
            Log("MVR four views obstacle, session so far: %s: %llu times in %llu frames, first %llu, latest %llu, stops %u%s",
                FourBlockText(b).c_str(), (unsigned long long)b.n, (unsigned long long)b.frames, (unsigned long long)b.first,
                (unsigned long long)b.last, b.stops, b.soft ? " (goes away by itself)" : "");
        }
        if (g_four.blocksLost)
            Log("MVR four views obstacles past the %u kept: %llu times", kFourBlocks, (unsigned long long)g_four.blocksLost);
    }
    if (!totals) {
        g_four.st = FourStats{};
        g_trkTot.checks += g_trk.checks;
        g_trkTot.misPs += g_trk.misPs;
        g_trkTot.misCb += g_trk.misCb;
        g_trkTot.misSrv += g_trk.misSrv;
        g_trkTot.cbReads += g_trk.cbReads;
        g_trkTot.fourChecks += g_trk.fourChecks;
        g_trkTot.misFour += g_trk.misFour;
    }
    const TrackStats& t = totals ? g_trkTot : g_trk;
    if (g_trackMode || t.checks || t.cbReads) {
        const bool bad = t.misPs || t.misCb || t.misSrv || t.misFour;
        Log("MVR draw state%s (O1 step 3, mvr_state_track %d, slot 3 hooks %s): PS slot 3 read back %llu times; "
            "checked against PS*Get* %llu draws, mismatches: PS %llu, slot 3 %llu, views %llu; draws with four views %llu, mismatches %llu%s",
            totals ? " (session)" : "", g_trackMode, g_cbTracked ? "on" : "MISSING", (unsigned long long)t.cbReads,
            (unsigned long long)t.checks, (unsigned long long)t.misPs, (unsigned long long)t.misCb,
            (unsigned long long)t.misSrv, (unsigned long long)t.fourChecks, (unsigned long long)t.misFour, bad ? " (MISMATCH: the hooks miss a state change)" : "");
    }
    if (!totals) {
        s = Stats{};
        g_fs = FwdStats{};
        g_lts = LtStats{};
        g_ts = FwdTStats{};
        g_ks = KeepStats{};
        g_trk = TrackStats{};
    }
}

void Shutdown() {
    if (!g_installed) return;
    Protect("Shutdown", [&] { ReleaseAll(); });
}

void TestSetup(ID3D11DeviceContext* ctx, const void* phase1Vtable, const void* buildVtable, CloneFn clone,
               JitterFn jitter) {
    g_testCtx = ctx;
    g_phase1Vt = (uintptr_t)phase1Vtable;
    g_buildVt = (uintptr_t)buildVtable;
    g_cloneFn = clone;
    g_jitterFn = jitter;
    g_installed = true;
    g_on = true;
    InstallD3DHooks(ctx);
}

void SetSizes(uint32_t gameW, uint32_t gameH, uint32_t outerW, uint32_t outerH, uint32_t focusW, uint32_t focusH) {
    g_sz = Sizes{gameW, gameH, outerW, outerH, focusW, focusH};
    const bool cloned = gameW && (outerW != gameW || outerH != gameH);
    // B20 K4: focus at the game's size draws into the engine's textures, which outer R's group would overwrite for
    // focus R before focus L's group reads them: an identity focus set gives them focus R's twins.
    const bool identity = g_installed && Cfg().mvrCorner && Cfg().mvrForward && cloned && focusW == gameW &&
                          focusH == gameH;
    // With outer there too the engine's textures hold outer's images: focus gets clones of its own.
    g_focusOwn = g_installed && gameW && !cloned && focusW == gameW && focusH == gameH;
    if (!g_cloneFn) {
        clones::SetFocusIdentity(identity);
        clones::SetFocusOwn(g_focusOwn);
    }
    Log("MVR G-buffer: game %u x %u, outer %u x %u, focus %u x %u%s%s%s", gameW, gameH, outerW, outerH, focusW, focusH,
        cloned ? "; outer is smaller than the game's size: its G-buffer pass and the forward pass from outer run in the "
                 "corner layout (B20)"
               : "",
        identity ? "; focus at the game's size gets an identity focus set (focus R's twins of the engine's textures, "
                   "B20 K4)"
                 : "",
        g_focusOwn ? "; all at one size: focus gets clones of its own at that size" : "");
}

void SetSceneSizes(uint32_t outerW, uint32_t outerH, uint32_t focusW, uint32_t focusH) {
    g_scene = Sizes{g_sz.gw, g_sz.gh, outerW, outerH, focusW, focusH};
    if (!outerW || !focusW) return;
    const bool cloned = g_sz.gw && (outerW != g_sz.gw || outerH != g_sz.gh);
    Log("MVR G-buffer: DLSS SR: outer's scene %u x %u, focus's %u x %u; while DLSS runs the G-buffer pass takes them%s",
        outerW, outerH, focusW, focusH,
        cloned ? " in the corner layout (B20, the slices at the larger per axis), and so do the early SSAO and lights "
                 "and the forward pass from outer (B20 K4: focus R into twins of focus's scene clones)"
               : "; the early SSAO and lights and the forward pass from outer too (B20 K4: focus R into twins of focus's "
                 "scene clones)");
}

void SetSrActive(bool on) { g_srActive = on; }

// The first viewports of other sizes in the corner layout, each logged once per session with the pass, the sizes,
// the bound target and the game's call.
struct OddViewport {
    float x, y, w, h;
    bool forward;
};
std::vector<OddViewport> g_oddVpSeen;
constexpr size_t kOddVpLogs = 12;

void LogOddViewport(ID3D11DeviceContext* c, const D3D11_VIEWPORT& v, void* caller) {
    const Pass& p = g_p;
    for (const OddViewport& o : g_oddVpSeen)
        if (o.forward == p.forward && Near(o.x, v.TopLeftX) && Near(o.y, v.TopLeftY) && Near(o.w, v.Width) &&
            Near(o.h, v.Height))
            return;
    if (g_oddVpSeen.size() >= kOddVpLogs) return;
    g_oddVpSeen.push_back({v.TopLeftX, v.TopLeftY, v.Width, v.Height, p.forward});
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    {
        Internal in;
        c->OMGetRenderTargets(1, &rtv, &dsv);
    }
    const std::string rt = ViewText(rtv), ds = ViewText(dsv);
    if (rtv) rtv->Release();
    if (dsv) dsv->Release();
    Log("MVR G-buffer: viewport %.1f x %.1f at (%.1f, %.1f) in outer %s's %s pass in the corner layout (outer %u x %u, "
        "slices %u x %u, focus %u x %u%s), bound target %s, depth %s, from %s (frame %llu); the pass leaves focus's to "
        "the focus group%s",
        v.Width, v.Height, v.TopLeftX, v.TopLeftY, kEye[p.eye & 1], p.forward ? "forward" : "G-buffer", p.w, p.h,
        p.sw, p.sh, p.fw, p.fh, p.sr ? ", DLSS SR's scene sizes" : "", rt.c_str(), ds.c_str(),
        caller ? CodeAt(caller).c_str() : "the engine's request", (unsigned long long)g_frame,
        g_oddVpSeen.size() == kOddVpLogs ? " (further ones only counted)" : "");
}

bool MapViewports(ID3D11DeviceContext* c, UINT n, D3D11_VIEWPORT* vps, void* caller) {
    if (t_pass && !t_internal && (g_p.inst || g_p.four) && vps && c == Imm()) {
        // As they are: the game sets some that no draw uses (its full size before outer's), so the next draw with two
        // views judges them and sets viewport 1 (SetViewViewports).
        Pass& p = g_p;
        p.vpCheck = true;
        if (!p.corner || p.paused || !n) return false;
        D3D11_VIEWPORT v = vps[0];
        float k = 1;
        p.vpScale = MapScaled(v, p.w, p.h, p.w, p.h, &k) ? k : 1;
        return false;
    }
    // B20 K4: a forward pass paused at targets of another size (the 1/2 size f9) draws with the game's viewports.
    if (!t_pass || t_internal || !g_p.corner || g_p.vpOuter || g_p.paused || !vps || c != Imm()) return false;
    Pass& p = g_p;
    bool changed = false;
    for (UINT i = 0; i < n; ++i) {
        D3D11_VIEWPORT& v = vps[i];
        const D3D11_VIEWPORT was = v;
        float k = 1;
        // Outer's size or its share (1/2, 1/4) becomes the slices' same share; one already at the slices' stays.
        if (MapScaled(v, p.w, p.h, p.sw, p.sh, &k) || MapScaled(v, p.sw, p.sh, p.sw, p.sh, &k)) {
            if (i == 0) p.vpScale = k;
            changed |= v.Width != was.Width || v.Height != was.Height;
        } else {
            ++p.oddViewports;
            Guard([&] { LogOddViewport(c, v, caller); });  // a fault here only loses the line
        }
    }
    p.vpCheck = true;
    return changed;
}

void TestOriginal(OriginalFn fn) { g_origFn = fn; }

void TestNative(NativeFn isArray, WantArrayFn want, SliceFn slice, OuterSliceFn outerSlice) {
    g_nativeFn = isArray;
    g_wantFn = want;
    g_sliceFn = slice;
    g_outerSliceFn = outerSlice;
    // As a clone generation change in the game (OnFrameStart): the copies are made again at their next bind.
    g_views.clear();
    for (Copy& cp : g_copies) cp = Copy{};
}

void TestSceneSlices(WantSceneFn want) { g_wantSceneFn = want; }
void TestViewClones(SliceFn slice, NativeFn twin) {
    g_viewSliceFn = slice;
    g_viewTwinFn = twin;
    g_cloneGen = ~clones::Generation();
}

TestState TestGet() { return g_test; }

ID3D11Texture2D* TestLinearDepth(ID3D11DeviceContext* c, UINT w, UINT h, UINT* slice) {
    UINT s = 0;
    const ComPtr<ID3D11Texture2D> t = LinearDepthOfDraw(c, w, h, s);
    if (slice) *slice = s;
    return t.Get();  // the bound view keeps it
}

void TestDepthBias(int steps, float slope, bool dilate) {
    g_testBias = steps;
    g_testSlope = slope;
    g_testDilate = dilate;
}
ID3D11Texture2D* TestArray(int k) { return k >= 0 && k < (int)g_copies.size() ? g_copies[k].arr.Get() : nullptr; }

void TestForward(const void* phase3Vtable) {
    g_phase3Vt = (uintptr_t)phase3Vtable;
    g_fshot = FwdShot{};
    g_fshot.armed = true;
    g_fshot.frame = g_frame;
    g_earlyOk[0] = g_frame;
}

TestForwardState TestForwardGet() {
    TestForwardState t;
    const FwdShot& sh = g_fshot;
    const Pass& p = sh.pass;
    t.outerDone = sh.outerDone;
    t.focusDone = sh.focusDone;
    t.failed = p.failed;
    t.why = p.failed ? p.why : sh.why;
    t.draws = p.draws;
    t.plainDraws = p.plainDraws;
    t.psPatchedDraws = p.psPatchedDraws;
    t.psCbRebinds = p.psCbRebinds;
    t.srvMisses = p.srvMisses;
    t.copyIns = p.copyIns;
    t.binds = p.binds;
    t.mapFailures = p.mapFailures;
    t.viewsFailures = p.viewsFailures;
    t.copiedBack = p.copiedBack;
    t.pauses = p.pauses;
    t.pausedDraws = p.pausedDraws;
    t.pausedClears = p.pausedClears;
    t.stashed = sh.n;
    return t;
}

ID3D11Texture2D* TestForwardStash(int k) { return k >= 0 && k < g_fwdN ? g_fwd[k].tex.Get() : nullptr; }

void TestForwardLive(const void* phase3Vtable) {
    g_phase3Vt = (uintptr_t)phase3Vtable;
    g_forwardOn = true;
    g_fshot = FwdShot{};
    g_testLive = TestLive{};
    g_early = 1;
    g_earlyOk[0] = g_frame;
    FocusState& f = g_focus[0];
    f.decided = f.skip = f.early = f.earlyLights = true;
}

void TestEarly(const void* ssaoVtable, const void* phase2Vtable, const void* phase3Vtable) {
    g_ssaoVt = (uintptr_t)ssaoVtable;
    g_phase2Vt = (uintptr_t)phase2Vtable;
    g_phase3Vt = (uintptr_t)phase3Vtable;
    g_early = ssaoVtable ? 1 : 0;
}

uint64_t TestOuterRPasses() {
    g_enabled = g_forwardOn = true;
    g_mode = Mode::Skip;
    g_early = 1;
    g_stash[1].valid = true;
    g_stash[1].frame = g_fwdOk[1] = g_frame;
    return g_rSkip.frames;
}

void TestEarlyMark(int eye) {
    if (eye < 0 || eye > 1) return;
    FocusState& f = g_focus[eye];
    f.decided = f.skip = f.early = f.earlyLights = true;
    g_earlyOk[eye] = g_frame;
}

TestLtState TestLtGet() { return g_testLt; }
ID3D11ShaderResourceView* TestEarlyMap(ID3D11DeviceContext* c, int eye, ID3D11Resource* map, DXGI_FORMAT fmt) {
    if (!EnsureGpu(c) || eye < 0 || eye > 1) return nullptr;
    g_ltEarlyFrame[eye] = g_frame;
    ID3D11Texture2D* t = nullptr;
    return EarlyMapSrv(eye, map, fmt, &t);
}

TestLiveTrackState TestLiveTrackGet() {
    TestLiveTrackState t;
    for (int e = 0; e < 2; ++e) {
        t.skipped[e] = g_ltot.skipped[e];
        t.builds[e] = g_ltot.builds[e];
        t.ran[e] = g_ltot.ran[e];
    }
    t.checked = g_ltot.checked;
    t.reads = g_ltot.reads;
    t.stopped = g_ltStopped;
    t.why = g_ltLastWhy;
    return t;
}

TestLiveState TestLiveGet() {
    TestLiveState t;
    const TestLive& s = g_testLive;
    t.passes = s.passes;
    t.ok = s.ok;
    t.blurOuter = g_ttot.blurOuter[0];
    t.blurFocus = g_ttot.blurFocus[0];
    t.blurWarned = g_blurWarned;
    t.focusSkipped = s.focusSkipped;
    t.buildSkipped = s.buildSkipped;
    t.otherClears = s.otherClears;
    t.otherClearMisses = s.otherClearMisses;
    t.twinEntries = (unsigned)g_twinOrigs.size();
    t.velBinds = s.velBinds;
    t.velFilled = s.velFilled;
    t.velSkippedDraws = s.velSkippedDraws;
    t.velDrawn = s.velDrawn;
    t.native = s.native;
    t.copiedBack = s.copiedBack;
    t.copyIns = s.copyIns;
    t.clearFills = s.clearFills;
    t.msTargets = s.msTargets;
    t.colorSkips = s.colorSkips;
    t.sliceTargets = s.sliceTargets;
    t.sliceClears = s.sliceClears;
    t.focusDepthClears = s.focusDepthClears;
    t.otherDraws = s.otherDraws;
    t.composites = s.composites;
    t.otherTargets = s.otherTargets;
    t.why = s.why;
    t.faults = g_liveFaults;
    t.faultOff = g_liveFaultOff;
    t.on = On();
    t.transparentPasses = s.transparentPasses;
    t.transparentOk = s.transparentOk;
    t.transparentKept = s.transparentKept;
    t.transparentBackSkips = s.transparentBackSkips;
    t.transparentOutSkips = s.transparentOutSkips;
    t.transparentDepthWritten = s.transparentDepthWritten;
    t.focusFirst = s.focusFirst;
    t.focusLate = s.focusLate;
    t.focusHalf = s.focusHalf;
    return t;
}

void TestLiveFault(int raise, bool reset) {
    g_testFaults = raise;
    if (!reset) return;
    g_liveFaults = g_fwdTFaults = 0;
    g_liveFaultOff = false;
}

void TestSetForwardOther(bool on) { g_fwdOther = on; }
void TestSetGbufferWithForward(bool on) { g_gbufWithFwd = on; }

bool TestSlotOff() { return g_slotOff; }
uint64_t TestSlotDraws() { return g_slotDraws; }
void TestSlotReset() {
    g_slotOff = false;
    g_slotDraws = 0;
}

bool TestViews(ID3D11DeviceContext* ctx, uint32_t views) { return EnsureGpu(ctx) && SetViews(ctx, views); }

void TestEnd() {
    const bool faulted = g_test.faulted;
    g_test = TestState{};
    g_test.faulted = faulted;
}

}  // namespace qvfr::mvrpass
