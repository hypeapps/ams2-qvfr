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
#include "display_redraw_cover_ps.h"  // kDisplayCoverPS (fxc from shaders/display_redraw.hlsl)
#include "display_redraw_depth_cs.h"  // kDisplayDepthCS
#include "display_redraw_fill_cs.h"   // kDisplayFillCS
#include "dlaa.h"
#include "gpu.h"
#include "mvr_pass.h"
#include "samplers.h"

namespace qvfr::displayredraw {
namespace {

constexpr UINT kMinW = 256, kMinH = 128, kMaxSide = 4096;  // a display's texture
constexpr int kMaxDrawsPerEye = 32;  // per frame: other cars with the same display draw it too
constexpr uint64_t kKeepFrames = 600;  // without a display drawn the targets go after this many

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
    ID3D11Texture2D *color = nullptr, *cover = nullptr;
    ID3D11RenderTargetView *colorRtv = nullptr, *coverRtv = nullptr;
    ID3D11UnorderedAccessView* colorUav = nullptr;
    ID3D11ShaderResourceView *colorSrv = nullptr, *coverSrv = nullptr;
    // The depth of the test (slice 0 all in front: nothing of view 0 is drawn) and the texture its last slice comes from.
    ID3D11Texture2D *depth = nullptr, *depthIn = nullptr;
    ID3D11DepthStencilView* depthDsv = nullptr;
    ID3D11UnorderedAccessView* depthUav = nullptr;
    uint64_t frame = ~0ull;  // the frame of its content
    bool own = false;     // drawn in the view's own group
    bool taken = false;   // Result gave it to the displays pass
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

// The scene's target before the first display (render size), and its depth.
struct Scene {
    UINT w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
};
Scene g_scene, g_sceneDepth;

ID3D11Device* g_dev = nullptr;
ID3D11PixelShader* g_coverPs = nullptr;
ID3D11ComputeShader *g_fillCs = nullptr, *g_depthCs = nullptr;
ID3D11DepthStencilState* g_dss[2] = {};  // depth test on (LESS_EQUAL), without and with writes
ID3D11Buffer* g_fillCb = nullptr;
bool g_shadersFailed = false;
ID3D11SamplerState *g_samplerFor = nullptr, *g_sampler = nullptr;  // the game's (referenced) and it without the bias

// The latest views in PS slot 0 and whether each may be a display's texture. A view's address may be another one's
// later: the entries are forgotten every 64 frames, and a hit is checked again.
struct Seen {
    ID3D11ShaderResourceView* v = nullptr;
    uint32_t epoch = 0;
    bool display = false;
};
Seen g_seen[256];

uint64_t g_draws[3] = {}, g_own = 0, g_used[3] = {};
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
    Rel(t.depthUav);
    Rel(t.depthDsv);
    Rel(t.depthIn);
    Rel(t.depth);
    Rel(t.colorSrv);
    Rel(t.coverSrv);
    Rel(t.colorUav);
    Rel(t.colorRtv);
    Rel(t.coverRtv);
    Rel(t.color);
    Rel(t.cover);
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
    Rel(g_coverPs);
    Rel(g_fillCs);
    Rel(g_depthCs);
    for (auto*& d : g_dss) Rel(d);
    Rel(g_fillCb);
    Rel(g_samplerFor);
    Rel(g_sampler);
    Rel(g_dev);
    for (Seen& s : g_seen) s = Seen{};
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

bool IsDisplay(ID3D11DeviceContext* c, ID3D11ShaderResourceView* v) {
    const uint32_t epoch = (uint32_t)(FrameNow() / 64) + 1;
    Seen& s = g_seen[((uintptr_t)v >> 5) % 256];
    if (s.v == v && s.epoch == epoch && !s.display) return false;
    s = {v, epoch, LooksLikeDisplay(c, v)};
    return s.display;
}

bool EnsureShaders() {
    if (g_coverPs && g_fillCs && g_depthCs && g_fillCb && g_dss[0] && g_dss[1]) return true;
    if (g_shadersFailed) return false;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 48;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(g_dev->CreatePixelShader(kDisplayCoverPS, sizeof(kDisplayCoverPS), nullptr, &g_coverPs)) ||
        FAILED(g_dev->CreateComputeShader(kDisplayFillCS, sizeof(kDisplayFillCS), nullptr, &g_fillCs)) ||
        FAILED(g_dev->CreateComputeShader(kDisplayDepthCS, sizeof(kDisplayDepthCS), nullptr, &g_depthCs)) ||
        FAILED(g_dev->CreateBuffer(&bd, nullptr, &g_fillCb))) {
        g_shadersFailed = true;
        Log("Displays: ERROR: the shaders of the second draw could not be made");
        return false;
    }
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = TRUE;
    dd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    for (int i = 0; i < 2; ++i) {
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
    d.Format = DXGI_FORMAT_R8_UNORM;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(hr)) hr = g_dev->CreateTexture2D(&d, nullptr, &t.cover);
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
    rd.Texture2DArray = {0, 0, slices};
    rd.Format = fmt;
    if (SUCCEEDED(hr)) hr = g_dev->CreateRenderTargetView(t.color, &rd, &t.colorRtv);
    rd.Format = DXGI_FORMAT_R8_UNORM;
    if (SUCCEEDED(hr)) hr = g_dev->CreateRenderTargetView(t.cover, &rd, &t.coverRtv);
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
    sd.Format = DXGI_FORMAT_R8_UNORM;
    if (SUCCEEDED(hr)) hr = g_dev->CreateShaderResourceView(t.cover, &sd, &t.coverSrv);
    // A depth target cannot be written by a compute shader: a second texture of the same family takes its result.
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (SUCCEEDED(hr)) hr = g_dev->CreateTexture2D(&d, nullptr, &t.depth);
    d.ArraySize = 1;
    d.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    if (SUCCEEDED(hr)) hr = g_dev->CreateTexture2D(&d, nullptr, &t.depthIn);
    D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
    dd.Texture2DArray = {0, 0, slices};
    if (SUCCEEDED(hr)) hr = g_dev->CreateDepthStencilView(t.depth, &dd, &t.depthDsv);
    ud.Format = DXGI_FORMAT_R32_FLOAT;
    ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    ud.Texture2D.MipSlice = 0;
    if (SUCCEEDED(hr)) hr = g_dev->CreateUnorderedAccessView(t.depthIn, &ud, &t.depthUav);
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

// The scene's target `src` (subresource `sub`) before the first display into the target's last slice, enlarged; its depth
// `depth` (`depthSub`) the same way.
bool Fill(ID3D11DeviceContext* c, Target& t, ID3D11Texture2D* src, UINT sub, DXGI_FORMAT fmt, ID3D11Texture2D* depth,
          UINT depthSub, UINT fw, UINT fh, const float shift[2]) {
    D3D11_TEXTURE2D_DESC zd{};
    depth->GetDesc(&zd);
    DXGI_FORMAT tex{}, view{};
    if (!DepthFormats(zd.Format, tex, view) || !EnsureScene(g_sceneDepth, zd.Width, zd.Height, tex, view) ||
        !EnsureScene(g_scene, fw, fh, fmt, fmt))
        return false;
    const D3D11_BOX box{0, 0, 0, fw, fh, 1};
    c->CopySubresourceRegion(g_scene.tex, 0, 0, 0, 0, src, sub, &box);
    // A depth target is copied as a whole subresource only.
    c->CopySubresourceRegion(g_sceneDepth.tex, 0, 0, 0, 0, depth, depthSub, nullptr);
    struct {
        float toRender[2], shift[2];
        uint32_t renderSize[2], outSize[2], slice, pad[3];
    } cb{{(float)fw / t.w, (float)fh / t.h}, {shift[0], shift[1]}, {fw, fh}, {t.w, t.h}, t.slices - 1, {}};
    static_assert(sizeof(cb) == 48, "FillParams in shaders/display_redraw.hlsl");
    c->UpdateSubresource(g_fillCb, 0, nullptr, &cb, 0, 0);
    ID3D11ComputeShader* cs = nullptr;
    ID3D11Buffer* oldCb = nullptr;
    ID3D11ShaderResourceView* oldSrv = nullptr;
    ID3D11UnorderedAccessView* oldUav = nullptr;
    c->CSGetShader(&cs, nullptr, nullptr);
    c->CSGetConstantBuffers(0, 1, &oldCb);
    c->CSGetShaderResources(0, 1, &oldSrv);
    c->CSGetUnorderedAccessViews(0, 1, &oldUav);
    c->CSSetConstantBuffers(0, 1, &g_fillCb);
    c->CSSetShader(g_fillCs, nullptr, 0);
    c->CSSetShaderResources(0, 1, &g_scene.srv);
    c->CSSetUnorderedAccessViews(0, 1, &t.colorUav, nullptr);
    c->Dispatch((t.w + 7) / 8, (t.h + 7) / 8, 1);
    c->CSSetShader(g_depthCs, nullptr, 0);
    c->CSSetShaderResources(0, 1, &g_sceneDepth.srv);
    c->CSSetUnorderedAccessViews(0, 1, &t.depthUav, nullptr);
    c->Dispatch((t.w + 7) / 8, (t.h + 7) / 8, 1);
    c->CSSetUnorderedAccessViews(0, 1, &oldUav, nullptr);
    c->CSSetShaderResources(0, 1, &oldSrv);
    c->CSSetConstantBuffers(0, 1, &oldCb);
    c->CSSetShader(cs, nullptr, 0);
    Rel(cs);
    Rel(oldCb);
    Rel(oldSrv);
    Rel(oldUav);
    c->ClearDepthStencilView(t.depthDsv, D3D11_CLEAR_DEPTH, 0.0f, 0);
    c->CopySubresourceRegion(t.depth, t.slices - 1, 0, 0, 0, t.depthIn, 0, nullptr);
    return true;
}

void Redraw(ID3D11DeviceContext* c, int group, ID3D11ShaderResourceView* display, DrawFn draw, void* arg) {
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
        if (!mvrpass::SecondViewNow(c, s, &why)) {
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
    float factor[4] = {};
    UINT mask = 0;
    ID3D11RasterizerState* rs = nullptr;
    ID3D11SamplerState* sampler = nullptr;
    ID3D11Texture2D *target = nullptr, *depth = nullptr;
    ID3D11DepthStencilState* dss = nullptr;
    UINT stencilRef = 0;
    ID3D11PixelShader* ps = nullptr;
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
        if (!EnsureShaders() || !EnsureTarget(t, eye, out.w, out.h, s.slice + 1, rd.Format))
            return Skipped("the module's targets or shaders are missing");

        UINT nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {}, big[2] = {};
        c->RSGetViewports(&nvp, vp);
        if (!nvp || nvp > 2) return Skipped("no viewport, or more than two");
        if (own && (std::fabs(vp[0].Width - s.fw) > 1 || std::fabs(vp[0].Height - s.fh) > 1))
            return Skipped("the view's render size differs from its latest DLSS input");
        const float kx = (float)out.w / s.fw, ky = (float)out.h / s.fh;
        const float shift[2] = {s.jitterKnown ? 0.5f * s.jitter[0] : 0.0f, s.jitterKnown ? -0.5f * s.jitter[1] : 0.0f};
        for (UINT i = 0; i < nvp; ++i)
            big[i] = {(vp[i].TopLeftX - shift[0]) * kx, (vp[i].TopLeftY - shift[1]) * ky, vp[i].Width * kx,
                      vp[i].Height * ky, vp[i].MinDepth, vp[i].MaxDepth};
        c->OMGetBlendState(&bs, factor, &mask);
        c->RSGetState(&rs);
        c->PSGetSamplers(0, 1, &sampler);
        c->PSGetShader(&ps, nullptr, nullptr);
        c->OMGetDepthStencilState(&dss, &stencilRef);
        D3D11_DEPTH_STENCIL_DESC dd{};
        if (dss) dss->GetDesc(&dd);
        // The scene's depth for the test: the focus view's slice of the bound depth target.
        UINT depthSub = 0;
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
            depthSub = D3D11CalcSubresource(0, slice, zd.MipLevels);
        }
        if (!depth) return Skipped("it is drawn without a depth test");
        D3D11_RASTERIZER_DESC rsd{};
        if (rs) rs->GetDesc(&rsd);
        UINT nsc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_RECT sc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        c->RSGetScissorRects(&nsc, sc);
        ID3D11ShaderResourceView* mips = nullptr;
        {
            mvrpass::OwnCalls mine;
            clones::RawScope raw;
            if (!own) mvrpass::SetTwoViews(c, false);
            mips = MipsFor(c, display, group);
            if (mips && first) {
                if (Fill(c, t, target, D3D11CalcSubresource(0, base + s.slice, td.MipLevels), rd.Format, depth, depthSub,
                         s.fw, s.fh, shift)) {
                    const float zero[4] = {};
                    c->ClearRenderTargetView(t.coverRtv, zero);
                    t.frame = frame;
                    t.own = own;
                    t.taken = false;
                    t.draws = 0;
                } else {
                    mips = nullptr;
                }
            }
            if (!own) mvrpass::SetTwoViews(c, true);
            if (mips) {
                c->OMSetRenderTargets(1, &t.colorRtv, t.depthDsv);
                c->OMSetDepthStencilState(g_dss[dd.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL], 0);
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
        draw(arg);
        {
            mvrpass::OwnCalls mine;
            clones::RawScope raw;
            c->OMSetRenderTargets(1, &t.coverRtv, t.depthDsv);
            c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
            c->PSSetShader(g_coverPs, nullptr, 0);
        }
        draw(arg);
        {
            mvrpass::OwnCalls mine;
            clones::RawScope raw;
            c->PSSetShader(ps, nullptr, 0);
            c->OMSetBlendState(bs, factor, mask);
            c->PSSetShaderResources(0, 1, &display);
            c->PSSetSamplers(0, 1, &sampler);
            c->OMSetRenderTargets(1, rtv, dsv);
            c->OMSetDepthStencilState(dss, stencilRef);
            c->RSSetViewports(nvp, vp);
            if (rs && rsd.ScissorEnable) c->RSSetScissorRects(nsc, sc);
        }
        ++t.draws;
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
    Rel(ps);
}

}  // namespace

bool Wanted() { return !g_dead; }

void OnDraw(ID3D11DeviceContext* c, DrawFn draw, void* arg) {
    if (g_dead || c != Imm()) return;
    const int group = GroupNow();
    if (group > 3 || (group >= 0 && !g_test.c && samplers::AfterTaa())) return;
    const Output& out = g_out[group < 0 ? 0 : 3 + (group & 1)];
    if (!out.w || out.frame + 3 < FrameNow()) return;  // DLSS does not run
    ID3D11ShaderResourceView* v = nullptr;
    if (group >= 0) {
        v = clones::PsView(c, 0);
    } else {  // without the eye groups nothing keeps PsView's record up to date
        c->PSGetShaderResources(0, 1, &v);
        if (v) v->Release();  // the context keeps it bound
    }
    if (!v || !IsDisplay(c, v)) return;
    Guard("a display's second draw", [&] { Redraw(c, group, v, draw, arg); });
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
        "views %llu; put over DLSS's result focus L %llu / R %llu, without quad views %llu; not drawn again: %s%s",
        (unsigned long long)g_draws[0], (unsigned long long)g_draws[1], (unsigned long long)(g_own - g_draws[2]),
        (unsigned long long)g_draws[2], (unsigned long long)g_used[0], (unsigned long long)g_used[1],
        (unsigned long long)g_used[2], skips.empty() ? "none" : skips.c_str(), g_dead ? "; OFF after a fault" : "");
}

void Shutdown() { ReleaseAll(); }

void TestSetup(ID3D11DeviceContext* c, int group, unsigned long long frame, const float jitter[2]) {
    g_test = Test{c, group, frame, {}};
    if (jitter) memcpy(g_test.jitter, jitter, sizeof(g_test.jitter));
}
TestState TestGet() {
    TestState t;
    t.draws = g_draws[0] + g_draws[1] + g_draws[2];
    t.own = g_own;
    for (const Skip& s : g_skips) t.skips += s.n;
    t.dead = g_dead;
    return t;
}

}  // namespace qvfr::displayredraw
