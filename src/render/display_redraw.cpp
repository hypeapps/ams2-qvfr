#include "display_redraw.h"

#include <windows.h>

#include <d3d11_1.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "clones.h"
#include "common.h"
#include "display_redraw_depth_ps.h"  // kDisplayDepthPS (fxc from shaders/display_redraw.hlsl)
#include "display_redraw_fill_cs.h"   // kDisplayFillCS
#include "display_redraw_full_vs.h"   // kDisplayFullVS
#include "dlaa.h"
#include "gpu.h"
#include "mvr_pass.h"
#include "samplers.h"

namespace qvfr::displayredraw {

uint64_t g_meshes[kMeshes / 64] = {};
uint32_t g_turn = kTurns;

namespace {

constexpr UINT kMinW = 256, kMinH = 128, kMaxSide = 4096;  // a display's texture
constexpr int kMaxDrawsPerEye = 32;  // per frame: other cars with the same display draw it too
constexpr uint64_t kKeepFrames = 600;  // without a display drawn the targets go after this many
// More new meshes with a display than this within so many frames: the meshes change, every draw is looked at.
constexpr int kMaxNewMeshes = 48;
constexpr uint64_t kNewMeshFrames = 512;

template <class T>
void Rel(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

bool g_dead = false;

// The smoke test's stand-ins (TestSetup).
struct Test {
    ID3D11DeviceContext* c = nullptr;
    int group = -1;
    uint64_t frame = 0;
    float jitter[2] = {};
};
Test g_test;
uint64_t FrameNow() { return g_test.c ? g_test.frame : dlaa::Frame(); }
ID3D11DeviceContext* Imm() { return g_test.c ? g_test.c : gpu::Context(); }
int GroupNow() { return g_test.c ? g_test.group : samplers::Group(); }
bool JitterNow(float out[2]) {
    if (!g_test.c) return dlaa::FrameJitter(out);
    memcpy(out, g_test.jitter, sizeof(g_test.jitter));
    return true;
}

template <class F>
void Guard(const char* where, F&& f) {
    if (g_dead) return;
    unsigned long code = 0;
    __try {
        f();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        g_dead = true;
        Log("Displays: ERROR: exception 0x%08lX in %s; the displays are not drawn again in this session", code, where);
    }
}

// The sizes of each view (NoteOutput), from its latest DLSS evaluation.
struct Output {
    UINT iw = 0, ih = 0, w = 0, h = 0;
    uint64_t frame = 0;
};
Output g_out[5];

// The module's targets of a view: `slices` of w x h, the display in the last one (view 1 of the MVR pass; slice 0
// takes view 0). Without MVR one slice.
struct Target {
    UINT w = 0, h = 0, slices = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* color = nullptr;
    ID3D11RenderTargetView* colorRtv = nullptr;
    ID3D11UnorderedAccessView* colorUav = nullptr;
    ID3D11ShaderResourceView *colorSrv = nullptr, *coverSrv = nullptr;
    // The depth of the test: all slices, slice 0 of two (all in front: nothing of view 0 is drawn), the last one (the
    // scene's). Its stencil is 1 where a display was drawn (coverSrv).
    ID3D11Texture2D* depth = nullptr;
    ID3D11DepthStencilView *depthDsv = nullptr, *firstDsv = nullptr, *lastDsv = nullptr;
    uint64_t frame = ~0ull;  // the frame of its content
    bool own = false;     // drawn in the view's own group
    bool taken = false;   // Result gave it to the displays pass
    bool filled = false;  // the scene lies under the displays (Fill)
    int draws = 0;
};
constexpr int kStereo = 2;
Target g_target[3];  // focus L, focus R, the eyes without quad views
const char* const kTargetName[3] = {"focus L", "focus R", "the eyes"};
uint64_t g_eye = 0;  // evaluations without quad views: one more eye done

// The display's texture with all mip levels.
struct Mips {
    ID3D11Texture2D* src = nullptr;  // the game's (referenced: its address stays its own)
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    uint64_t frame = 0, eye = 0;
    int group = -1;
    UINT w = 0, h = 0;
};
std::vector<Mips> g_mips;

// The scene's target before the first blended display (render size), and its depth when the game's cannot be read in place.
struct Scene {
    UINT w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
};
Scene g_scene, g_sceneDepth;

ID3D11Device* g_dev = nullptr;
ID3D11ComputeShader* g_fillCs = nullptr;
ID3D11VertexShader* g_fullVs = nullptr;
ID3D11PixelShader* g_depthPs = nullptr;
// Depth test on (LESS_EQUAL) and the stencil set where it passes, without and with depth writes; no test, writes on (the
// scene's depth going in).
ID3D11DepthStencilState* g_dss[3] = {};
ID3D11Buffer *g_fillCb = nullptr, *g_depthBuf = nullptr;
ID3D11ShaderResourceView* g_depthParams = nullptr;
bool g_shadersFailed = false;
ID3D11SamplerState *g_samplerFor = nullptr, *g_sampler = nullptr;  // the game's (referenced) and it without the bias

uint64_t g_newMeshFrame = 0;  // the first frame that counts in g_newMeshes
int g_newMeshes = 0, g_meshCount = 0;
bool g_allMeshes = false;

// The views seen in PS slot 0 that are no display's texture: a pass has thousands of draws and hundreds of views. An
// entry is the view's address and the low bits of its slot's epoch. An address may be another view's later, so each entry
// is forgotten within 128 frames, a few slots per frame.
constexpr uint32_t kSeen = 4096;
uint64_t g_seen[kSeen];

uint64_t g_draws[3] = {}, g_own = 0, g_used[3] = {};
int g_most = 0;  // displays of one view in a frame
struct Skip {
    std::string why;
    uint64_t n = 0;
};
std::vector<Skip> g_skips;
unsigned g_targetLogs = 0, g_texLogs = 0;

void Skipped(const char* why) {
    for (Skip& s : g_skips)
        if (s.why == why) {
            ++s.n;
            return;
        }
    if (g_skips.size() < 16) {
        g_skips.push_back({why, 1});
        Log("Displays: a display was not drawn again: %s (frame %llu)", why, (unsigned long long)FrameNow());
    }
}

void ReleaseTarget(Target& t) {
    Rel(t.depthDsv);
    Rel(t.firstDsv);
    Rel(t.lastDsv);
    Rel(t.depth);
    Rel(t.colorSrv);
    Rel(t.coverSrv);
    Rel(t.colorUav);
    Rel(t.colorRtv);
    Rel(t.color);
    t = Target{};
}
void ReleaseMips(Mips& m) {
    Rel(m.srv);
    Rel(m.tex);
    Rel(m.src);
}
void ReleaseScene(Scene& s) {
    Rel(s.srv);
    Rel(s.tex);
    s = Scene{};
}
void ReleaseAll() {
    for (Target& t : g_target) ReleaseTarget(t);
    for (Mips& m : g_mips) ReleaseMips(m);
    g_mips.clear();
    ReleaseScene(g_scene);
    ReleaseScene(g_sceneDepth);
    Rel(g_fillCs);
    Rel(g_fullVs);
    Rel(g_depthPs);
    Rel(g_depthParams);
    Rel(g_depthBuf);
    for (auto*& d : g_dss) Rel(d);
    Rel(g_fillCb);
    Rel(g_samplerFor);
    Rel(g_sampler);
    Rel(g_dev);
    memset(g_seen, 0, sizeof(g_seen));
    g_shadersFailed = false;
}

bool Rgba8(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R8G8B8A8_TYPELESS || f == DXGI_FORMAT_R8G8B8A8_UNORM ||
           f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
           f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

ID3D11Texture2D* TextureOf(ID3D11View* v) {
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    ID3D11Texture2D* t = nullptr;
    if (r) r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t);
    Rel(r);
    return t;
}

bool LooksLikeDisplay(ID3D11DeviceContext* c, ID3D11ShaderResourceView* v) {
    ID3D11Texture2D* t = TextureOf(v);
    if (!t) return false;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    Rel(t);
    if (!Rgba8(d.Format) || d.MipLevels != 1 || d.ArraySize != 1 || d.SampleDesc.Count != 1 ||
        !(d.BindFlags & D3D11_BIND_RENDER_TARGET) || d.Width < kMinW || d.Height < kMinH || d.Width > kMaxSide ||
        d.Height > kMaxSide)
        return false;
    // The sizes of the views and of the bound viewport (the view that draws now).
    UINT views[11][2] = {};
    int n = 0;
    for (const Output& o : g_out) {
        views[n][0] = o.iw;
        views[n++][1] = o.ih;
        views[n][0] = o.w;
        views[n++][1] = o.h;
    }
    UINT nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    c->RSGetViewports(&nvp, vp);
    if (nvp) {
        views[n][0] = (UINT)std::lround(vp[0].Width);
        views[n++][1] = (UINT)std::lround(vp[0].Height);
    }
    return !IsViewTexture(d.Width, d.Height, views, n);
}

bool IsDisplay(ID3D11DeviceContext* c, ID3D11ShaderResourceView* v, uint64_t frame) {
    const uint64_t a = (uintptr_t)v;
    const uint32_t i = (uint32_t)((a >> 4) * 0x9E3779B1u) >> 20;
    static_assert(kSeen == 1u << 12);
    const uint64_t key = (a << 16) | ((((frame + (i & 127)) >> 7) + 1) & 0xFFFF);
    if (g_seen[i] == key) return false;
    if (LooksLikeDisplay(c, v)) return true;
    g_seen[i] = key;
    return false;
}

// A display was drawn by a mesh that was looked at only because it was its turn.
void NoteMesh(uint32_t slot, uint64_t frame) {
    if (g_meshes[slot >> 6] >> (slot & 63) & 1) return;
    g_meshes[slot >> 6] |= 1ull << (slot & 63);
    ++g_meshCount;
    if (frame >= g_newMeshFrame + kNewMeshFrames) {
        g_newMeshFrame = frame;
        g_newMeshes = 0;
    }
    if (++g_newMeshes <= kMaxNewMeshes) return;
    memset(g_meshes, 0xFF, sizeof(g_meshes));
    g_allMeshes = true;
    Log("Displays: the displays' meshes keep changing (%d new ones within %llu frames): every draw is looked at from now on",
        g_newMeshes, (unsigned long long)(frame - g_newMeshFrame + 1));
}

bool EnsureShaders() {
    if (g_fillCs && g_fullVs && g_depthPs && g_fillCb && g_depthParams && g_dss[0] && g_dss[1] && g_dss[2])
        return true;
    if (g_shadersFailed) return false;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 48;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(g_dev->CreateComputeShader(kDisplayFillCS, sizeof(kDisplayFillCS), nullptr, &g_fillCs)) ||
        FAILED(g_dev->CreateVertexShader(kDisplayFullVS, sizeof(kDisplayFullVS), nullptr, &g_fullVs)) ||
        FAILED(g_dev->CreatePixelShader(kDisplayDepthPS, sizeof(kDisplayDepthPS), nullptr, &g_depthPs)) ||
        FAILED(g_dev->CreateBuffer(&bd, nullptr, &g_fillCb))) {
        g_shadersFailed = true;
        Log("Displays: ERROR: the shaders of the second draw could not be made");
        return false;
    }
    bd.ByteWidth = 32;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.NumElements = 2;
    if (FAILED(g_dev->CreateBuffer(&bd, nullptr, &g_depthBuf)) ||
        FAILED(g_dev->CreateShaderResourceView(g_depthBuf, &sd, &g_depthParams))) {
        g_shadersFailed = true;
        Log("Displays: ERROR: the constants of the second draw could not be made");
        return false;
    }
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = TRUE;
    dd.StencilReadMask = dd.StencilWriteMask = 0xFF;
    dd.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS};
    dd.BackFace = dd.FrontFace;
    for (int i = 0; i < 3; ++i) {
        dd.StencilEnable = i < 2;
        dd.DepthFunc = i == 2 ? D3D11_COMPARISON_ALWAYS : D3D11_COMPARISON_LESS_EQUAL;
        dd.DepthWriteMask = i ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        if (FAILED(g_dev->CreateDepthStencilState(&dd, &g_dss[i]))) {
            g_shadersFailed = true;
            Log("Displays: ERROR: the depth states of the second draw could not be made");
            return false;
        }
    }
    return true;
}

bool EnsureTarget(Target& t, int eye, UINT w, UINT h, UINT slices, DXGI_FORMAT fmt) {
    if (t.color && t.w == w && t.h == h && t.slices == slices && t.fmt == fmt) return true;
    ReleaseTarget(t);
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = slices;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    HRESULT hr = g_dev->CreateTexture2D(&d, nullptr, &t.color);
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
    rd.Texture2DArray = {0, 0, slices};
    rd.Format = fmt;
    if (SUCCEEDED(hr)) hr = g_dev->CreateRenderTargetView(t.color, &rd, &t.colorRtv);
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = fmt;
    ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
    ud.Texture2DArray = {0, 0, slices};
    if (SUCCEEDED(hr)) hr = g_dev->CreateUnorderedAccessView(t.color, &ud, &t.colorUav);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    sd.Texture2DArray = {0, 1, slices - 1, 1};
    sd.Format = fmt;
    if (SUCCEEDED(hr)) hr = g_dev->CreateShaderResourceView(t.color, &sd, &t.colorSrv);
    d.Format = DXGI_FORMAT_R24G8_TYPELESS;
    d.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(hr)) hr = g_dev->CreateTexture2D(&d, nullptr, &t.depth);
    sd.Format = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    if (SUCCEEDED(hr)) hr = g_dev->CreateShaderResourceView(t.depth, &sd, &t.coverSrv);
    D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
    dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
    dd.Texture2DArray = {0, 0, slices};
    if (SUCCEEDED(hr)) hr = g_dev->CreateDepthStencilView(t.depth, &dd, &t.depthDsv);
    dd.Texture2DArray = {0, slices - 1, 1};
    if (SUCCEEDED(hr)) hr = g_dev->CreateDepthStencilView(t.depth, &dd, &t.lastDsv);
    dd.Texture2DArray = {0, 0, 1};
    if (SUCCEEDED(hr) && slices > 1) hr = g_dev->CreateDepthStencilView(t.depth, &dd, &t.firstDsv);
    if (FAILED(hr)) {
        ReleaseTarget(t);
        Log("Displays: ERROR: targets %ux%u x%u format %d failed (0x%08lX)", w, h, slices, (int)fmt, (unsigned long)hr);
        return false;
    }
    t.w = w;
    t.h = h;
    t.slices = slices;
    t.fmt = fmt;
    if (g_targetLogs < 8) {
        ++g_targetLogs;
        Log("Displays: targets for %s: %ux%u, %u slice(s), format %d", kTargetName[eye], w, h, slices, (int)fmt);
    }
    return true;
}

// The display's texture with mip levels, made once per eye group (the game draws its content again in each).
ID3D11ShaderResourceView* MipsFor(ID3D11DeviceContext* c, ID3D11ShaderResourceView* v, int group) {
    ID3D11Texture2D* src = TextureOf(v);
    if (!src) return nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
    v->GetDesc(&vd);
    Mips* m = nullptr;
    for (Mips& e : g_mips)
        if (e.src == src && e.fmt == vd.Format) m = &e;
    if (!m) {
        D3D11_TEXTURE2D_DESC d{};
        src->GetDesc(&d);
        if (g_texLogs < 12) {
            ++g_texLogs;
            Log("Displays: display texture %ux%u format %d (view %d)", d.Width, d.Height, (int)d.Format, (int)vd.Format);
        }
        d.MipLevels = 0;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        d.CPUAccessFlags = 0;
        d.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
        Mips e;
        e.fmt = vd.Format;
        e.w = d.Width;
        e.h = d.Height;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = vd.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = (UINT)-1;
        if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &e.tex)) ||
            FAILED(g_dev->CreateShaderResourceView(e.tex, &sd, &e.srv))) {
            ReleaseMips(e);
            Rel(src);
            return nullptr;
        }
        src->AddRef();
        e.src = src;
        if (g_mips.size() >= 6) {
            ReleaseMips(g_mips.front());
            g_mips.erase(g_mips.begin());
        }
        g_mips.push_back(e);
        m = &g_mips.back();
    }
    Rel(src);
    if (m->frame != FrameNow() || m->eye != g_eye || m->group != group) {
        m->frame = FrameNow();
        m->eye = g_eye;
        m->group = group;
        c->CopySubresourceRegion(m->tex, 0, 0, 0, 0, m->src, 0, nullptr);
        c->GenerateMips(m->srv);
    }
    return m->srv;
}

// The game's sampler without its mip bias, over all mip levels.
ID3D11SamplerState* SamplerFor(ID3D11SamplerState* s) {
    if (!s) return nullptr;
    if (s == g_samplerFor) return g_sampler;
    Rel(g_samplerFor);
    Rel(g_sampler);
    D3D11_SAMPLER_DESC d{};
    s->GetDesc(&d);
    d.MipLODBias = 0;
    d.MinLOD = 0;
    d.MaxLOD = FLT_MAX;
    if (FAILED(g_dev->CreateSamplerState(&d, &g_sampler))) return nullptr;
    s->AddRef();
    g_samplerFor = s;
    return g_sampler;
}

// A copy to read `src` (w x h x one slice, format `tex`) through a view of format `view`.
bool EnsureScene(Scene& s, UINT w, UINT h, DXGI_FORMAT tex, DXGI_FORMAT view) {
    if (s.tex && s.w == w && s.h == h && s.fmt == tex) return true;
    ReleaseScene(s);
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = tex;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = view;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &s.tex)) ||
        FAILED(g_dev->CreateShaderResourceView(s.tex, &sd, &s.srv))) {
        ReleaseScene(s);
        return false;
    }
    s.w = w;
    s.h = h;
    s.fmt = tex;
    return true;
}

// The typeless format a depth target can be copied to and the format that reads its depth.
bool DepthFormats(DXGI_FORMAT f, DXGI_FORMAT& tex, DXGI_FORMAT& view) {
    switch (f) {
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            tex = DXGI_FORMAT_R24G8_TYPELESS;
            view = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            return true;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            tex = DXGI_FORMAT_R32G8X24_TYPELESS;
            view = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            return true;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
            tex = DXGI_FORMAT_R32_TYPELESS;
            view = DXGI_FORMAT_R32_FLOAT;
            return true;
        default:
            return false;
    }
}

// The scene's target `src` (subresource `sub`) before the first blended display into the target's last slice, enlarged,
// where no display lies yet. Leaves the targets unbound (Redraw sets them).
bool Fill(ID3D11DeviceContext* c, Target& t, ID3D11Texture2D* src, UINT sub, DXGI_FORMAT fmt, UINT fw, UINT fh,
          const float shift[2]) {
    if (!EnsureScene(g_scene, fw, fh, fmt, fmt)) return false;
    const D3D11_BOX box{0, 0, 0, fw, fh, 1};
    c->CopySubresourceRegion(g_scene.tex, 0, 0, 0, 0, src, sub, &box);
    struct {
        float toRender[2], shift[2];
        uint32_t renderSize[2], outSize[2], slice, pad[3];
    } cb{{(float)fw / t.w, (float)fh / t.h}, {shift[0], shift[1]}, {fw, fh}, {t.w, t.h}, t.slices - 1, {}};
    static_assert(sizeof(cb) == 48, "FillParams in shaders/display_redraw.hlsl");
    c->UpdateSubresource(g_fillCb, 0, nullptr, &cb, 0, 0);
    ID3D11ComputeShader* cs = nullptr;
    ID3D11Buffer* oldCb = nullptr;
    ID3D11ShaderResourceView* oldSrv[2] = {};
    ID3D11UnorderedAccessView* oldUav = nullptr;
    c->CSGetShader(&cs, nullptr, nullptr);
    c->CSGetConstantBuffers(0, 1, &oldCb);
    c->CSGetShaderResources(0, 2, oldSrv);
    c->CSGetUnorderedAccessViews(0, 1, &oldUav);
    ID3D11ShaderResourceView* in[2] = {g_scene.srv, t.coverSrv};
    c->OMSetRenderTargets(0, nullptr, nullptr);  // FillDepth leaves the target's depth bound, its stencil is read here
    c->CSSetConstantBuffers(0, 1, &g_fillCb);
    c->CSSetShader(g_fillCs, nullptr, 0);
    c->CSSetShaderResources(0, 2, in);
    c->CSSetUnorderedAccessViews(0, 1, &t.colorUav, nullptr);
    c->Dispatch((t.w + 7) / 8, (t.h + 7) / 8, 1);
    c->CSSetUnorderedAccessViews(0, 1, &oldUav, nullptr);
    c->CSSetShaderResources(0, 2, oldSrv);
    c->CSSetConstantBuffers(0, 1, &oldCb);
    c->CSSetShader(cs, nullptr, 0);
    Rel(cs);
    Rel(oldCb);
    for (auto*& v : oldSrv) Rel(v);
    Rel(oldUav);
    return true;
}

// The scene's depth `depth` (array slice `slice`) into the target's last slice, enlarged; slice 0 of two all in front. Leaves
// the pass's targets unbound, the viewport, the depth state and PS slot 0 changed (Redraw sets them), the rest as it was.
bool FillDepth(ID3D11DeviceContext* c, Target& t, ID3D11Texture2D* depth, UINT slice, UINT fw, UINT fh,
               const float shift[2]) {
    D3D11_TEXTURE2D_DESC zd{};
    depth->GetDesc(&zd);
    DXGI_FORMAT tex{}, view{};
    if (!DepthFormats(zd.Format, tex, view)) return false;
    c->OMSetRenderTargets(0, nullptr, nullptr);  // the depth is read
    ID3D11ShaderResourceView* in[2] = {nullptr, g_depthParams};
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = view;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    sd.Texture2DArray = {0, 1, slice, 1};
    if ((zd.BindFlags & D3D11_BIND_SHADER_RESOURCE) && zd.Format == tex) {
        if (FAILED(g_dev->CreateShaderResourceView(depth, &sd, &in[0]))) return false;
    } else {
        if (!EnsureScene(g_sceneDepth, zd.Width, zd.Height, tex, view)) return false;
        // A depth target is copied as a whole subresource only.
        c->CopySubresourceRegion(g_sceneDepth.tex, 0, 0, 0, 0, depth, D3D11CalcSubresource(0, slice, zd.MipLevels), nullptr);
        sd.Texture2DArray.FirstArraySlice = 0;
        if (FAILED(g_dev->CreateShaderResourceView(g_sceneDepth.tex, &sd, &in[0]))) return false;
    }
    const float params[8] = {(float)fw / t.w, (float)fh / t.h, shift[0], shift[1], (float)(fw - 1), (float)(fh - 1), 0, 0};
    c->UpdateSubresource(g_depthBuf, 0, nullptr, params, 0, 0);
    if (t.firstDsv) c->ClearDepthStencilView(t.firstDsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
    c->ClearDepthStencilView(t.lastDsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);

    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11HullShader* hs = nullptr;
    ID3D11DomainShader* ds = nullptr;
    ID3D11GeometryShader* gs = nullptr;
    ID3D11InputLayout* layout = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topology{};
    ID3D11RasterizerState* rs = nullptr;
    ID3D11ShaderResourceView* old1 = nullptr;
    c->VSGetShader(&vs, nullptr, nullptr);
    c->PSGetShader(&ps, nullptr, nullptr);
    c->HSGetShader(&hs, nullptr, nullptr);
    c->DSGetShader(&ds, nullptr, nullptr);
    c->GSGetShader(&gs, nullptr, nullptr);
    c->IAGetInputLayout(&layout);
    c->IAGetPrimitiveTopology(&topology);
    c->RSGetState(&rs);
    c->PSGetShaderResources(1, 1, &old1);
    if (hs) c->HSSetShader(nullptr, nullptr, 0);
    if (ds) c->DSSetShader(nullptr, nullptr, 0);
    if (gs) c->GSSetShader(nullptr, nullptr, 0);
    c->IASetInputLayout(nullptr);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(g_fullVs, nullptr, 0);
    c->PSSetShader(g_depthPs, nullptr, 0);
    c->RSSetState(nullptr);
    const D3D11_VIEWPORT vp{0, 0, (float)t.w, (float)t.h, 0, 1};
    c->RSSetViewports(1, &vp);
    c->OMSetDepthStencilState(g_dss[2], 0);
    c->OMSetRenderTargets(0, nullptr, t.lastDsv);
    c->PSSetShaderResources(0, 2, in);
    c->Draw(3, 0);
    ID3D11ShaderResourceView* back[2] = {nullptr, old1};
    c->PSSetShaderResources(0, 2, back);  // the game's depth is free to be bound again
    c->RSSetState(rs);
    c->PSSetShader(ps, nullptr, 0);
    c->VSSetShader(vs, nullptr, 0);
    c->IASetPrimitiveTopology(topology);
    c->IASetInputLayout(layout);
    if (hs) c->HSSetShader(hs, nullptr, 0);
    if (ds) c->DSSetShader(ds, nullptr, 0);
    if (gs) c->GSSetShader(gs, nullptr, 0);
    Rel(in[0]);
    Rel(vs);
    Rel(ps);
    Rel(hs);
    Rel(ds);
    Rel(gs);
    Rel(layout);
    Rel(rs);
    Rel(old1);
    return true;
}

// `k`: which of the draw's focus views (mvrpass::SecondViews).
void Redraw(ID3D11DeviceContext* c, int group, int k, ID3D11ShaderResourceView* display, DrawFn draw, void* arg) {
    const bool stereo = group < 0, own = stereo || group >= 2;
    mvrpass::SecondView s;
    if (own) {
        s.eye = stereo ? kStereo : group - 2;
        s.slice = 0;
        float o[2] = {};
        s.jitterKnown = JitterNow(o);
        if (s.jitterKnown) memcpy(s.jitter, o, sizeof(o));
    } else {
        const char* why = nullptr;
        if (!mvrpass::SecondViewNow(c, k, s, &why)) {
            if (why) Skipped(why);
            return;
        }
    }
    const int eye = s.eye;
    const Output& out = g_out[stereo ? 0 : 3 + eye];
    const uint64_t frame = FrameNow();
    if (own) {
        s.fw = out.iw;
        s.fh = out.ih;
    } else if (s.fw != out.iw || s.fh != out.ih) {
        return Skipped("the view's render size differs from its latest DLSS input");
    }
    Target& t = g_target[eye];
    const bool first = t.frame != frame || t.own != own || t.taken;
    if (!first && t.draws >= kMaxDrawsPerEye) return Skipped("more display draws than the limit in one frame");
    {
        // The targets are made on the game's device: another one, and everything is made again.
        ID3D11Device* dev = nullptr;
        c->GetDevice(&dev);
        if (g_dev && dev != g_dev) ReleaseAll();
        Rel(dev);
    }

    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11BlendState* bs = nullptr;
    ID3D11RasterizerState* rs = nullptr;
    ID3D11SamplerState* sampler = nullptr;
    ID3D11Texture2D *target = nullptr, *depth = nullptr;
    ID3D11DepthStencilState* dss = nullptr;
    UINT stencilRef = 0;
    [&] {
        c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, &dsv);
        for (int i = 1; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            if (rtv[i]) return;  // the G-buffer pass
        if (!rtv[0] || !(target = TextureOf(rtv[0]))) return;
        D3D11_TEXTURE2D_DESC td{};
        target->GetDesc(&td);
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        rtv[0]->GetDesc(&rd);
        if (td.SampleDesc.Count != 1) return Skipped("the scene's target is multisampled");
        if (td.Width < s.fw || td.Height < s.fh) return;  // a target of another size
        if (rd.Format != DXGI_FORMAT_R11G11B10_FLOAT && rd.Format != DXGI_FORMAT_R16G16B16A16_FLOAT)
            return Skipped("the target of the display's draw is not the scene's colour");
        const UINT base = rd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ? rd.Texture2DArray.FirstArraySlice : 0;
        if (base + s.slice >= td.ArraySize) return Skipped("the focus view's slice is not in the bound target");
        if (!g_dev) c->GetDevice(&g_dev);
        if (!EnsureShaders() || !EnsureTarget(t, eye, out.w, out.h, s.view ? 2 : s.slice + 1, rd.Format))
            return Skipped("the module's targets or shaders are missing");

        UINT nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {}, big[4] = {};
        c->RSGetViewports(&nvp, vp);
        if (!nvp || (nvp > 2 && !(s.view && nvp == 4))) return Skipped("no viewport, or more than two");
        if (own && (std::fabs(vp[0].Width - s.fw) > 1 || std::fabs(vp[0].Height - s.fh) > 1))
            return Skipped("the view's render size differs from its latest DLSS input");
        const float kx = (float)out.w / s.fw, ky = (float)out.h / s.fh;
        const float shift[2] = {s.jitterKnown ? 0.5f * s.jitter[0] : 0.0f, s.jitterKnown ? -0.5f * s.jitter[1] : 0.0f};
        for (UINT i = 0; i < nvp; ++i) {
            if (s.view && (int)i != s.view) continue;  // the four views: the others draw nothing
            big[i] = {(vp[i].TopLeftX - shift[0]) * kx, (vp[i].TopLeftY - shift[1]) * ky, vp[i].Width * kx,
                      vp[i].Height * ky, vp[i].MinDepth, vp[i].MaxDepth};
        }
        c->OMGetBlendState(&bs, nullptr, nullptr);
        c->RSGetState(&rs);
        c->PSGetSamplers(0, 1, &sampler);
        c->OMGetDepthStencilState(&dss, &stencilRef);
        D3D11_DEPTH_STENCIL_DESC dd{};
        if (dss) dss->GetDesc(&dd);
        // The scene's depth for the test: the focus view's slice of the bound depth target.
        UINT depthSlice = 0;
        if (dsv && dss && dd.DepthEnable &&
            (dd.DepthFunc == D3D11_COMPARISON_LESS || dd.DepthFunc == D3D11_COMPARISON_LESS_EQUAL ||
             dd.DepthFunc == D3D11_COMPARISON_EQUAL) &&
            (depth = TextureOf(dsv))) {
            D3D11_TEXTURE2D_DESC zd{};
            depth->GetDesc(&zd);
            D3D11_DEPTH_STENCIL_VIEW_DESC zv{};
            dsv->GetDesc(&zv);
            const UINT slice =
                s.slice + (zv.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY ? zv.Texture2DArray.FirstArraySlice : 0);
            if (zd.SampleDesc.Count != 1 || slice >= zd.ArraySize || zd.Width < s.fw || zd.Height < s.fh) Rel(depth);
            depthSlice = slice;
        }
        if (!depth) return Skipped("it is drawn without a depth test");
        D3D11_RASTERIZER_DESC rsd{};
        if (rs) rs->GetDesc(&rsd);
        UINT nsc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_RECT sc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        c->RSGetScissorRects(&nsc, sc);
        D3D11_BLEND_DESC bd{};
        if (bs) bs->GetDesc(&bd);
        const bool blends = bd.RenderTarget[0].BlendEnable != FALSE;
        ID3D11ShaderResourceView* mips = nullptr;
        {
            mvrpass::OwnCalls mine;
            clones::RawScope raw;
            if (!own) mvrpass::SetTwoViews(c, false);
            mips = MipsFor(c, display, group);
            bool ready = mips != nullptr;
            if (ready && first && (ready = FillDepth(c, t, depth, depthSlice, s.fw, s.fh, shift))) {
                t.frame = frame;
                t.own = own;
                t.taken = t.filled = false;
                t.draws = 0;
            }
            if (ready && blends && !t.filled)
                ready = t.filled = Fill(c, t, target, D3D11CalcSubresource(0, base + s.slice, td.MipLevels), rd.Format, s.fw,
                                        s.fh, shift);
            if (!ready) {
                mips = nullptr;
                c->PSSetShaderResources(0, 1, &display);
                c->OMSetRenderTargets(1, rtv, dsv);
                c->OMSetDepthStencilState(dss, stencilRef);
                c->RSSetViewports(nvp, vp);
            }
            if (!own) mvrpass::SetTwoViews(c, true);
            if (mips) {
                c->OMSetRenderTargets(1, &t.colorRtv, t.depthDsv);
                c->OMSetDepthStencilState(g_dss[dd.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL], 1);
                c->RSSetViewports(nvp, big);
                if (rs && rsd.ScissorEnable) {
                    const D3D11_RECT all[2] = {{0, 0, (LONG)t.w, (LONG)t.h}, {0, 0, (LONG)t.w, (LONG)t.h}};
                    c->RSSetScissorRects(2, all);
                }
                c->PSSetShaderResources(0, 1, &mips);
                if (ID3D11SamplerState* plain = SamplerFor(sampler)) c->PSSetSamplers(0, 1, &plain);
            }
        }
        if (!mips) return Skipped("the display's texture with mip levels or the scene under it could not be made");
        if (s.view) mvrpass::OneViewIntoSlice1(c, s.view);
        draw(arg);
        if (s.view) mvrpass::OneViewIntoSlice1(c, -1);
        {
            mvrpass::OwnCalls mine;
            clones::RawScope raw;
            c->PSSetShaderResources(0, 1, &display);
            c->PSSetSamplers(0, 1, &sampler);
            c->OMSetRenderTargets(1, rtv, dsv);
            c->OMSetDepthStencilState(dss, stencilRef);
            c->RSSetViewports(nvp, vp);
            if (rs && rsd.ScissorEnable) c->RSSetScissorRects(nsc, sc);
        }
        g_most = std::max(g_most, ++t.draws);
        ++g_draws[eye];
        g_own += own;
    }();
    for (auto*& v : rtv) Rel(v);
    Rel(dsv);
    Rel(bs);
    Rel(rs);
    Rel(sampler);
    Rel(target);
    Rel(depth);
    Rel(dss);
}

}  // namespace

void OnDraw(ID3D11DeviceContext* c, uint32_t slot, DrawFn draw, void* arg) {
    if (g_dead || g_turn == kTurns || c != Imm()) return;
    const int group = GroupNow();
    if (group > 3 || (group >= 0 && !g_test.c && samplers::AfterTaa())) return;
    const Output& out = g_out[group < 0 ? 0 : 3 + (group & 1)];
    const uint64_t frame = FrameNow();
    if (!out.w || out.frame + 3 < frame) return;  // DLSS does not run
    if ((group == 0 || group == 1) && !g_test.c && !mvrpass::InLiveForward()) return;  // the displays are drawn there
    ID3D11ShaderResourceView* v = nullptr;
    if (group >= 0) {
        v = clones::PsView(c, 0);
    } else {  // without the eye groups nothing keeps PsView's record up to date
        c->PSGetShaderResources(0, 1, &v);
        if (v) v->Release();  // the context keeps it bound
    }
    if (!v || !IsDisplay(c, v, frame)) return;
    NoteMesh(slot, frame);
    Guard("a display's second draw", [&] {
        const int n = group == 0 ? mvrpass::SecondViews() : 1;
        for (int k = 0; k < n; ++k) Redraw(c, group, k, v, draw, arg);
    });
}

void NoteOutput(int view, UINT iw, UINT ih, UINT w, UINT h) {
    if (view >= 0 && view < 5) g_out[view] = {iw, ih, w, h, FrameNow()};
}

bool IsViewTexture(UINT w, UINT h, const UINT (*views)[2], int n) {
    auto pow2 = [](UINT v) { return v && !(v & (v - 1)); };
    const bool anyShape = pow2(w) && pow2(h);
    for (int i = 0; i < n; ++i) {
        const UINT vw = views[i][0], vh = views[i][1];
        if (!vw || !vh) continue;
        for (UINT k = 1; k <= 8; k *= 2)
            if (std::abs((int)w - (int)(vw / k)) <= 1 && std::abs((int)h - (int)(vh / k)) <= 1) return true;
        if (!anyShape && std::fabs((double)w * vh / ((double)h * vw) - 1.0) < 0.01) return true;
    }
    return false;
}

bool Result(int view, UINT w, UINT h, ID3D11ShaderResourceView* srv[2]) {
    const int eye = view ? view - 3 : kStereo;
    Target& t = g_target[eye];
    if (!view) ++g_eye;
    if (g_dead || !t.draws || t.taken || t.frame != FrameNow()) return false;
    t.taken = true;
    if (t.w != w || t.h != h) return false;
    srv[0] = t.colorSrv;
    srv[1] = t.coverSrv;
    ++g_used[eye];
    return true;
}

void OnFrameStart(bool dlss) {
    const uint64_t frame = FrameNow();
    g_turn = dlss && !g_dead ? (uint32_t)(frame % kTurns) : kTurns;
    for (Target& t : g_target)
        if (t.color && (!dlss || g_dead || t.frame + kKeepFrames < frame)) ReleaseTarget(t);
}

void LogStats() {
    if (!g_draws[0] && !g_draws[1] && !g_draws[2] && g_skips.empty()) return;
    std::string skips;
    for (const Skip& s : g_skips) {
        char b[192];
        snprintf(b, sizeof(b), "%s%s %llu", skips.empty() ? "" : "; ", s.why.c_str(), (unsigned long long)s.n);
        skips += b;
    }
    Log("Displays drawn again after DLSS (session): draws focus L %llu / R %llu (in the focus groups %llu), without quad "
        "views %llu, at most %d in a view, by %d meshes%s; put over DLSS's result focus L %llu / R %llu, without quad "
        "views %llu; not drawn again: %s%s",
        (unsigned long long)g_draws[0], (unsigned long long)g_draws[1], (unsigned long long)(g_own - g_draws[2]),
        (unsigned long long)g_draws[2], g_most, g_meshCount,
        g_allMeshes ? " (they keep changing: every draw is looked at)" : "", (unsigned long long)g_used[0],
        (unsigned long long)g_used[1], (unsigned long long)g_used[2], skips.empty() ? "none" : skips.c_str(),
        g_dead ? "; OFF after a fault" : "");
}

void Shutdown() { ReleaseAll(); }

void TestSetup(ID3D11DeviceContext* c, int group, unsigned long long frame, const float jitter[2]) {
    g_test = Test{c, group, frame, {}};
    if (jitter) memcpy(g_test.jitter, jitter, sizeof(g_test.jitter));
    g_turn = c ? (uint32_t)(frame % kTurns) : kTurns;
}
TestState TestGet() {
    TestState t;
    t.draws = g_draws[0] + g_draws[1] + g_draws[2];
    t.own = g_own;
    for (const Skip& s : g_skips) t.skips += s.n;
    t.dead = g_dead;
    t.all = g_allMeshes;
    return t;
}

}  // namespace qvfr::displayredraw
