// Frame generation's warp: see framegen_warp.h.
//
// Ported from Sim-QVFR (src/layer/framegen.cpp: push_map, warp_draw), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include "framegen_warp.h"

#include <d3d11_1.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "framegen_flow.h"
#include "framegen_warp_choose_ps.h"  // kFramegenWarpChoosePS (fxc from shaders/framegen_warp.hlsl)
#include "framegen_warp_flow_cs.h"    // kFramegenWarpFlowCS
#include "framegen_warp_land_cs.h"    // kFramegenWarpLandCS
#include "framegen_warp_ps.h"         // kFramegenWarpPS
#include "framegen_warp_push_ps.h"    // kFramegenWarpPushPS
#include "framegen_warp_reduce_ps.h"  // kFramegenWarpReducePS
#include "framegen_warp_tone_ps.h"    // kFramegenWarpTonePS
#include "framegen_warp_turned_ps.h"  // kFramegenWarpTurnedPS
#include "framegen_warp_vs.h"         // kFramegenWarpVS
#include "framegen_warp_want_ps.h"    // kFramegenWarpWantPS

namespace qvfr::fgwarp {

namespace {

using Microsoft::WRL::ComPtr;

// The cbuffers of framegen_warp.hlsl.
struct WarpCb {
    float outTan[4], outerTan[4], focusTan[4], size[4], focus[4], jit[4], thr[4], pushInfo[4], hist[4], hrot[3][4], drift[4], look[4], content[4];
};
static_assert(sizeof(WarpCb) == 15 * 16);
struct PushCb {
    float scale[4], viewTan[4], prevTan[4], viewSize[4], hm[3][4];
};
static_assert(sizeof(PushCb) == 7 * 16);

struct Map {  // a texture of ours
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11UnorderedAccessView> uav;  // in rtv's place: a landing map
    ComPtr<ID3D11ShaderResourceView> srv;
    UINT w = 0, h = 0;
    uint64_t bytes = 0;
    int64_t time = 0;  // tone: its frame
};

// Views of the composed eyes and of the swapchains' images, by texture; each holds its texture.
struct CachedView {
    ID3D11Texture2D* tex = nullptr;  // compared only
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11RenderTargetView> rtv;
    uint64_t used = 0;
};
constexpr int kCachedViews = 16;

struct Pipeline {
    ID3D11Device* dev = nullptr;  // compared only; everything below belongs to it
    bool failed = false;
    ComPtr<ID3DDeviceContextState> state;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> push, warp, tone, turned, want, choose, reduce;
    ComPtr<ID3D11ComputeShader> land, flow;
    ComPtr<ID3D11Buffer> warpCb, pushCb;
    ComPtr<ID3D11SamplerState> sampler, point;
    // Kept between frames, per eye.
    Map toneMap[2][2];  // frame N's and the one's before
    Map turnedMap[2];
    Map vectorsMap[2];
    int64_t flowTime[2] = {};  // the frame the vectors are for
    // Written and read within an eye's draw; per view (outer, focus).
    Map toldMap[2];   // the push by the game's vectors
    Map pushMap[2];   // the one drawn by
    Map depthMap[2];  // with flow: the depth that goes with it
    Map wantMap[2];
    Map landMap[2];
    Map flowMap;
    Map reducedMotion, reducedDepth;  // the focus view at the eye's density
    CachedView views[kCachedViews];
    uint64_t clock = 0;
};

LogFn g_log = nullptr;
bool g_useFlow = false, g_useSharp = true;
Pipeline g_p;
Stats g_st;
int g_failLogs = 0;

void Say(const char* fmt, ...) {
    if (!g_log) return;
    char buf[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(buf, sizeof(buf), fmt, a);
    va_end(a);
    g_log(buf);
}

bool Fail(const char* why) {
    ++g_st.failed;
    if (g_failLogs++ < 4) Say("Frame generation: an eye not drawn: %s", why);
    return false;
}

bool MakeMap(Map& m, UINT w, UINT h, DXGI_FORMAT format, UINT texelBytes, bool compute = false) {
    if (m.tex && m.w == w && m.h == h) return true;
    g_st.bytes -= m.bytes;
    m = Map{};
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (compute ? D3D11_BIND_UNORDERED_ACCESS : D3D11_BIND_RENDER_TARGET);
    if (FAILED(g_p.dev->CreateTexture2D(&d, nullptr, &m.tex)) ||
        FAILED(compute ? g_p.dev->CreateUnorderedAccessView(m.tex.Get(), nullptr, &m.uav)
                       : g_p.dev->CreateRenderTargetView(m.tex.Get(), nullptr, &m.rtv)) ||
        FAILED(g_p.dev->CreateShaderResourceView(m.tex.Get(), nullptr, &m.srv))) {
        m = Map{};
        return false;
    }
    m.w = w;
    m.h = h;
    m.bytes = (uint64_t)w * h * texelBytes;
    g_st.bytes += m.bytes;
    return true;
}

CachedView& ViewOf(ID3D11Texture2D* tex, DXGI_FORMAT format) {
    CachedView* old = &g_p.views[0];
    for (CachedView& v : g_p.views) {
        if (v.tex == tex && v.format == format) {
            v.used = ++g_p.clock;
            return v;
        }
        if (v.used < old->used) old = &v;
    }
    *old = CachedView{};
    old->tex = tex;
    old->format = format;
    old->used = ++g_p.clock;
    return *old;
}
ID3D11ShaderResourceView* SrvOf(ID3D11Texture2D* tex, DXGI_FORMAT format) {
    CachedView& v = ViewOf(tex, format);
    if (!v.srv) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = format;
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipLevels = 1;
        g_p.dev->CreateShaderResourceView(tex, &d, &v.srv);
    }
    if (!v.srv) v = CachedView{};
    return v.srv.Get();
}
ID3D11RenderTargetView* RtvOf(ID3D11Texture2D* tex, DXGI_FORMAT format) {
    CachedView& v = ViewOf(tex, format);
    if (!v.rtv) {
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        d.Format = format;
        d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        g_p.dev->CreateRenderTargetView(tex, &d, &v.rtv);
    }
    if (!v.rtv) v = CachedView{};
    return v.rtv.Get();
}

void Rows(const float (&m)[9], float (&to)[3][4]) {
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) to[r][c] = m[r * 3 + c];
}

// One full-screen pass; leaves no input or target bound.
void Pass(ID3D11DeviceContext* c, std::initializer_list<ID3D11RenderTargetView*> to, UINT w, UINT h, ID3D11PixelShader* ps,
          UINT first, std::initializer_list<ID3D11ShaderResourceView*> in) {
    const D3D11_VIEWPORT vp{0, 0, (float)w, (float)h, 0, 1};
    c->RSSetViewports(1, &vp);
    c->OMSetRenderTargets((UINT)to.size(), to.begin(), nullptr);
    c->PSSetShaderResources(first, (UINT)in.size(), in.begin());
    c->PSSetShader(ps, nullptr, 0);
    c->Draw(3, 0);
    ID3D11ShaderResourceView* none[16] = {};
    c->PSSetShaderResources(first, (UINT)in.size(), none);
    c->OMSetRenderTargets(0, nullptr, nullptr);
}
// One compute pass over w x h texels, an output at `slot`; leaves none bound.
void Compute(ID3D11DeviceContext* c, ID3D11ComputeShader* cs, UINT w, UINT h, UINT slot, ID3D11UnorderedAccessView* out,
             UINT first, std::initializer_list<ID3D11ShaderResourceView*> in) {
    ID3D11ShaderResourceView* none[16] = {};
    ID3D11UnorderedAccessView* noOut = nullptr;
    c->CSSetShader(cs, nullptr, 0);
    c->CSSetUnorderedAccessViews(slot, 1, &out, nullptr);
    c->CSSetShaderResources(first, (UINT)in.size(), in.begin());
    c->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    c->CSSetShaderResources(first, (UINT)in.size(), none);
    c->CSSetUnorderedAccessViews(slot, 1, &noOut, nullptr);
}

Geometry GeometryOf(const EyeSource& s, const ViewSource& v) {
    Geometry g;
    memcpy(g.outTan, s.tan, sizeof(g.outTan));
    memcpy(g.viewTan, v.tan, sizeof(g.viewTan));
    g.outW = (float)s.w;
    g.outH = (float)s.h;
    g.viewW = (float)v.w;
    g.viewH = (float)v.h;
    return g;
}

// `drift`: the push takes the eye's own move in. With flow that waits for PSChoose.
void SetView(ID3D11DeviceContext* c, const EyeSource& s, const ViewSource& v, const Head& head, bool drift) {
    PushCb k{};
    const Vec2 scale = VectorScale(GeometryOf(s, v));
    k.scale[0] = scale.x;
    k.scale[1] = scale.y;
    k.scale[2] = v.jitter[0];
    k.scale[3] = v.jitter[1];
    memcpy(k.viewTan, v.tan, sizeof(k.viewTan));
    memcpy(k.prevTan, v.prevTan, sizeof(k.prevTan));
    k.viewSize[0] = (float)v.w;
    k.viewSize[1] = (float)v.h;
    k.viewSize[2] = v.headInVectors ? 1.0f : 0.0f;
    k.viewSize[3] = drift ? 1.0f : 0.0f;
    Rows(head.turn, k.hm);
    for (int r = 0; r < 3; ++r) k.hm[r][3] = head.move[r];
    c->UpdateSubresource(g_p.pushCb.Get(), 0, nullptr, &k, 0, 0);
}

bool ValidTan(const float (&t)[4]) { return t[1] > t[0] && t[2] > t[3]; }
bool Usable(const ViewSource& v) { return v.motion && v.depth && v.w && v.h && ValidTan(v.tan) && ValidTan(v.prevTan); }

UINT HalfOf(uint32_t v) { return (v + 1) / 2; }

// The eye's pixels across the view: what its maps need at most. False: the view is not denser (by 10%). Within 2 of the
// size made before that one stays, so a window that moves does not make the maps again.
bool ReducedSize(const EyeSource& s, const ViewSource& v, UINT& w, UINT& h) {
    const double px = (double)s.w * (v.tan[1] - v.tan[0]) / (s.tan[1] - s.tan[0]);
    const double py = (double)s.h * (v.tan[2] - v.tan[3]) / (s.tan[2] - s.tan[3]);
    if (v.w <= px * 1.1 && v.h <= py * 1.1) return false;
    w = (UINT)std::clamp(std::ceil(px), 1.0, (double)v.w);
    h = (UINT)std::clamp(std::ceil(py), 1.0, (double)v.h);
    const Map& m = g_p.reducedMotion;
    if (m.tex && std::abs((int)m.w - (int)w) <= 2 && std::abs((int)m.h - (int)h) <= 2) w = m.w, h = m.h;
    return true;
}
// The focus view as read at the reduced maps' size: their textures, its jitter in their texels.
void UseReduced(ViewSource& v) {
    const Map &motion = g_p.reducedMotion, &depth = g_p.reducedDepth;
    v.jitter[0] *= (float)motion.w / (float)v.w;
    v.jitter[1] *= (float)motion.h / (float)v.h;
    v.motion = motion.srv;
    v.depth = depth.srv;
    v.w = motion.w;
    v.h = motion.h;
}
// Fills the reduced maps from the full view `v`.
void Reduce(ID3D11DeviceContext* c, const ViewSource& v) {
    const Map &motion = g_p.reducedMotion, &depth = g_p.reducedDepth;
    PushCb k{};
    k.viewSize[0] = (float)motion.w;
    k.viewSize[1] = (float)motion.h;
    c->UpdateSubresource(g_p.pushCb.Get(), 0, nullptr, &k, 0, 0);
    Pass(c, {motion.rtv.Get(), depth.rtv.Get()}, motion.w, motion.h, g_p.reduce.Get(), 1, {v.motion.Get(), v.depth.Get()});
}
// The eye's tone maps of frame N and of the one before: their index, -1 without.
void FindTones(int eye, const EyeSource& s, int& now, int& before) {
    now = before = -1;
    for (int k = 0; k < 2; ++k) {
        const Map& m = g_p.toneMap[eye][k];
        if (!m.tex || m.w != HalfOf(s.w) || m.h != HalfOf(s.h)) continue;
        if (s.beforeTime > 0 && m.time == s.beforeTime) before = k;
        if (m.time == s.time) now = k;
    }
}

// `flow`: the optical flow's vectors are in, so the colour check has nothing to add.
void SetWarp(ID3D11DeviceContext* c, const EyeSource& s, const ViewSource* focus, bool before, bool flow, float fraction,
             const Head& head) {
    const Thresholds t = ThresholdsOf(kSuppression);
    WarpCb k{};
    memcpy(k.outTan, s.tan, sizeof(k.outTan));
    memcpy(k.outerTan, s.outer.tan, sizeof(k.outerTan));
    k.size[0] = (float)s.w;
    k.size[1] = (float)s.h;
    k.size[2] = (float)s.outer.w;
    k.size[3] = (float)s.outer.h;
    k.jit[0] = s.outer.jitter[0];
    k.jit[1] = s.outer.jitter[1];
    if (focus) {
        memcpy(k.focusTan, focus->tan, sizeof(k.focusTan));
        k.focus[0] = 1;
        k.focus[1] = s.feather;
        k.focus[2] = (float)focus->w;
        k.focus[3] = (float)focus->h;
        k.jit[2] = focus->jitter[0];
        k.jit[3] = focus->jitter[1];
    }
    k.thr[0] = t.residualPx;
    k.thr[1] = t.motionPx;
    k.thr[2] = t.depthRatio;
    k.thr[3] = t.on ? 1.0f : 0.0f;
    k.pushInfo[0] = fraction;
    k.pushInfo[1] = (float)s.w * kMotionLimit;
    k.pushInfo[2] = s.outer.depthTerms[0];
    k.pushInfo[3] = s.outer.depthTerms[1];
    k.hist[0] = before && !flow ? 1.0f : 0.0f;
    k.hist[1] = (float)HalfOf(s.w);
    k.hist[2] = (float)HalfOf(s.h);
    k.hist[3] = kColourMismatch;
    Rows(head.turn, k.hrot);
    memcpy(k.drift, s.drift, sizeof(s.drift));
    k.drift[3] = s.drift[0] || s.drift[1] || s.drift[2] ? 1.0f : 0.0f;
    k.look[0] = g_useSharp ? 1.0f : 0.0f;
    // The outer view's place in the eye, whole pixels: with a view crop the eye is black around it.
    const float perX = (float)s.w / (s.tan[1] - s.tan[0]), perY = (float)s.h / (s.tan[2] - s.tan[3]);
    k.content[0] = std::clamp(std::round((s.outer.tan[0] - s.tan[0]) * perX), 0.0f, (float)s.w);
    k.content[1] = std::clamp(std::round((s.tan[2] - s.outer.tan[2]) * perY), 0.0f, (float)s.h);
    k.content[2] = std::clamp(std::round((s.outer.tan[1] - s.tan[0]) * perX), 0.0f, (float)s.w);
    k.content[3] = std::clamp(std::round((s.tan[2] - s.outer.tan[3]) * perY), 0.0f, (float)s.h);
    c->UpdateSubresource(g_p.warpCb.Get(), 0, nullptr, &k, 0, 0);
}

// The module's own pipeline state in the game's place.
class OwnState {
public:
    explicit OwnState(ID3D11DeviceContext* c) {
        if (FAILED(c->QueryInterface(IID_PPV_ARGS(&c1_)))) return;
        c1_->SwapDeviceContextState(g_p.state.Get(), &game_);
        ID3D11SamplerState* samplers[2] = {g_p.sampler.Get(), g_p.point.Get()};
        ID3D11Buffer* cb[2] = {g_p.warpCb.Get(), g_p.pushCb.Get()};
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(g_p.vs.Get(), nullptr, 0);
        c->PSSetSamplers(0, 2, samplers);
        c->PSSetConstantBuffers(0, 2, cb);
        c->CSSetConstantBuffers(0, 2, cb);
    }
    ~OwnState() {
        if (c1_) c1_->SwapDeviceContextState(game_.Get(), nullptr);
    }
    OwnState(const OwnState&) = delete;
    OwnState& operator=(const OwnState&) = delete;
    explicit operator bool() const { return c1_ != nullptr; }

private:
    ComPtr<ID3D11DeviceContext1> c1_;
    ComPtr<ID3DDeviceContextState> game_;
};

}  // namespace

void SetLog(LogFn fn) { g_log = fn; }

bool Ready(ID3D11DeviceContext* c) {
    if (!c) return false;
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    if (dev.Get() != g_p.dev) {
        Release();
        g_p.dev = dev.Get();
    }
    if (g_p.failed) return false;
    if (g_p.warp) return true;
    g_p.failed = true;
    ComPtr<ID3D11Device1> dev1;
    ComPtr<ID3D11DeviceContext1> c1;
    const D3D_FEATURE_LEVEL level = dev->GetFeatureLevel();
    const UINT flags = dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED
                           ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED
                           : 0;
    D3D11_BUFFER_DESC b{};
    b.Usage = D3D11_USAGE_DEFAULT;
    b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    HRESULT hr = dev.As(&dev1);
    if (SUCCEEDED(hr)) hr = c->QueryInterface(IID_PPV_ARGS(&c1));
    if (SUCCEEDED(hr))
        hr = dev1->CreateDeviceContextState(flags, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr,
                                            &g_p.state);
    if (SUCCEEDED(hr)) hr = dev->CreateVertexShader(kFramegenWarpVS, sizeof(kFramegenWarpVS), nullptr, &g_p.vs);
    if (SUCCEEDED(hr)) hr = dev->CreatePixelShader(kFramegenWarpPushPS, sizeof(kFramegenWarpPushPS), nullptr, &g_p.push);
    if (SUCCEEDED(hr)) hr = dev->CreatePixelShader(kFramegenWarpTonePS, sizeof(kFramegenWarpTonePS), nullptr, &g_p.tone);
    if (SUCCEEDED(hr)) hr = dev->CreatePixelShader(kFramegenWarpTurnedPS, sizeof(kFramegenWarpTurnedPS), nullptr, &g_p.turned);
    if (SUCCEEDED(hr)) hr = dev->CreatePixelShader(kFramegenWarpWantPS, sizeof(kFramegenWarpWantPS), nullptr, &g_p.want);
    if (SUCCEEDED(hr)) hr = dev->CreatePixelShader(kFramegenWarpChoosePS, sizeof(kFramegenWarpChoosePS), nullptr, &g_p.choose);
    if (SUCCEEDED(hr)) hr = dev->CreatePixelShader(kFramegenWarpReducePS, sizeof(kFramegenWarpReducePS), nullptr, &g_p.reduce);
    if (SUCCEEDED(hr)) hr = dev->CreateComputeShader(kFramegenWarpFlowCS, sizeof(kFramegenWarpFlowCS), nullptr, &g_p.flow);
    if (SUCCEEDED(hr)) hr = dev->CreateComputeShader(kFramegenWarpLandCS, sizeof(kFramegenWarpLandCS), nullptr, &g_p.land);
    if (SUCCEEDED(hr)) hr = dev->CreateSamplerState(&sd, &g_p.sampler);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    if (SUCCEEDED(hr)) hr = dev->CreateSamplerState(&sd, &g_p.point);
    b.ByteWidth = sizeof(WarpCb);
    if (SUCCEEDED(hr)) hr = dev->CreateBuffer(&b, nullptr, &g_p.warpCb);
    b.ByteWidth = sizeof(PushCb);
    if (SUCCEEDED(hr)) hr = dev->CreateBuffer(&b, nullptr, &g_p.pushCb);
    if (SUCCEEDED(hr)) hr = dev->CreatePixelShader(kFramegenWarpPS, sizeof(kFramegenWarpPS), nullptr, &g_p.warp);
    if (FAILED(hr)) {
        Say("Frame generation: the warp's shaders and states could not be made (0x%08lX)", (unsigned long)hr);
        return false;
    }
    g_p.failed = false;
    return true;
}

void UseFlow(bool on) { g_useFlow = on; }
void UseSharp(bool on) { g_useSharp = on; }

bool Prepare(ID3D11DeviceContext* c, int eye, const EyeSource& s, DXGI_FORMAT format) {
    if (eye < 0 || eye > 1 || !s.colour || !s.w || !s.h || !ValidTan(s.tan) || !Ready(c)) return false;
    ID3D11ShaderResourceView* colour = SrvOf(s.colour.Get(), format);
    if (!colour) return false;
    const UINT w = HalfOf(s.w), h = HalfOf(s.h);
    int now, before;
    FindTones(eye, s, now, before);
    const bool flow = g_useFlow && !fgflow::Off() && before >= 0 && g_p.flowTime[eye] != s.time;
    if (now >= 0 && !flow) return true;
    // The flow unit holds the textures it was given.
    for (const Map* m : {&g_p.toneMap[eye][0], &g_p.toneMap[eye][1]})
        if (m->tex && (m->w != w || m->h != h)) fgflow::Release();
    const OwnState own(c);
    if (!own) return false;
    SetWarp(c, s, nullptr, before >= 0, false, kFraction, HeadOf(s.pose, s.before));
    if (now < 0) {
        now = before == 0 ? 1 : 0;
        Map& m = g_p.toneMap[eye][now];
        m.time = 0;
        if (!MakeMap(m, w, h, fgflow::kImageFormat, 1)) return false;
        Pass(c, {m.rtv.Get()}, w, h, g_p.tone.Get(), 0, {colour});
        m.time = s.time;
    }
    if (!flow || now == before) return true;
    Map &turned = g_p.turnedMap[eye], &vectors = g_p.vectorsMap[eye];
    if (!MakeMap(turned, w, h, fgflow::kImageFormat, 1) ||
        !MakeMap(vectors, fgflow::Cells(w), fgflow::Cells(h), fgflow::kVectorFormat, 4))
        return true;
    Pass(c, {turned.rtv.Get()}, w, h, g_p.turned.Get(), 5, {g_p.toneMap[eye][before].srv.Get()});
    g_p.flowTime[eye] = 0;
    fgflow::SetLog(g_log);
    if (fgflow::Run(c, g_p.toneMap[eye][now].tex.Get(), turned.tex.Get(), vectors.tex.Get(), w, h)) g_p.flowTime[eye] = s.time;
    return true;
}

bool Draw(ID3D11DeviceContext* c, int eye, const EyeSource& s, ID3D11Texture2D* target, DXGI_FORMAT format,
          float fraction) {
    if (eye < 0 || eye > 1 || !s.colour || !target || !s.w || !s.h) return Fail("no image");
    if (!Usable(s.outer) || !ValidTan(s.tan)) return Fail("no vectors or field of view");
    if (!Ready(c)) return Fail("no shaders");
    ID3D11ShaderResourceView* colour = SrvOf(s.colour.Get(), format);
    ID3D11RenderTargetView* rtv = RtvOf(target, format);
    if (!colour || !rtv) return Fail("no view of the eye's image or of the target in its format");
    Prepare(c, eye, s, format);
    int now, before;
    FindTones(eye, s, now, before);
    bool flow = g_useFlow && now >= 0 && before >= 0 && g_p.flowTime[eye] == s.time;

    ViewSource focus = s.focus;
    const ViewSource* views[2] = {&s.outer, &focus};
    const int count = s.hasFocus && Usable(s.focus) ? 2 : 1;
    UINT rw = 0, rh = 0;
    const bool reduced = count == 2 && ReducedSize(s, s.focus, rw, rh) &&
                         MakeMap(g_p.reducedMotion, rw, rh, DXGI_FORMAT_R16G16_FLOAT, 4) &&
                         MakeMap(g_p.reducedDepth, rw, rh, DXGI_FORMAT_R32_FLOAT, 4);
    if (reduced) UseReduced(focus);
    bool made = true;
    for (int v = 0; v < count && made; ++v)
        made = MakeMap(g_p.pushMap[v], views[v]->w, views[v]->h, DXGI_FORMAT_R16G16_FLOAT, 4) &&
               MakeMap(g_p.landMap[v], views[v]->w, views[v]->h, DXGI_FORMAT_R32_UINT, 4, true);
    if (!made) return Fail("no texture for the push");
    const Map& vectors = g_p.vectorsMap[eye];
    flow = flow && MakeMap(g_p.flowMap, vectors.w, vectors.h, DXGI_FORMAT_R16G16_FLOAT, 4, true);
    for (int v = 0; v < count && flow; ++v)
        flow = MakeMap(g_p.toldMap[v], views[v]->w, views[v]->h, DXGI_FORMAT_R16G16_FLOAT, 4) &&
               MakeMap(g_p.depthMap[v], views[v]->w, views[v]->h, DXGI_FORMAT_R32_FLOAT, 4) &&
               MakeMap(g_p.wantMap[v], views[v]->w, views[v]->h, DXGI_FORMAT_R8_UNORM, 1);

    const OwnState own(c);
    if (!own) return Fail("no Direct3D 11.1 context");
    const Head head = HeadOf(s.pose, s.before);
    if (reduced) Reduce(c, s.focus);
    SetWarp(c, s, count == 2 ? &focus : nullptr, before >= 0, flow, fraction, head);
    if (flow)
        Compute(c, g_p.flow.Get(), vectors.w, vectors.h, 1, g_p.flowMap.uav.Get(), 10, {vectors.srv.Get()});
    ID3D11ShaderResourceView* depth[2] = {};
    for (int v = 0; v < count; ++v) {
        const UINT w = views[v]->w, h = views[v]->h;
        const Map& push = g_p.pushMap[v];
        depth[v] = views[v]->depth.Get();
        SetView(c, s, *views[v], head, !flow);
        Pass(c, {(flow ? g_p.toldMap[v] : push).rtv.Get()}, w, h, g_p.push.Get(), 1, {views[v]->motion.Get(), depth[v]});
        if (flow) {
            ID3D11ShaderResourceView* told = g_p.toldMap[v].srv.Get();
            Pass(c, {g_p.wantMap[v].rtv.Get()}, w, h, g_p.want.Get(), 1,
                 {told, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, g_p.toneMap[eye][now].srv.Get(),
                  g_p.turnedMap[eye].srv.Get(), nullptr, g_p.flowMap.srv.Get()});
            Pass(c, {push.rtv.Get(), g_p.depthMap[v].rtv.Get()}, w, h, g_p.choose.Get(), 1,
                 {told, depth[v], nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, g_p.flowMap.srv.Get(),
                  g_p.wantMap[v].srv.Get()});
            depth[v] = g_p.depthMap[v].srv.Get();
        }
        const UINT nowhere[4] = {UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX};
        c->ClearUnorderedAccessViewUint(g_p.landMap[v].uav.Get(), nowhere);
        Compute(c, g_p.land.Get(), w, h, 0, g_p.landMap[v].uav.Get(), 1, {push.srv.Get(), depth[v]});
    }
    Pass(c, {rtv}, s.w, s.h, g_p.warp.Get(), 0,
         {colour, g_p.pushMap[0].srv.Get(), depth[0], count == 2 ? g_p.pushMap[1].srv.Get() : nullptr, depth[1],
          before >= 0 ? g_p.toneMap[eye][before].srv.Get() : nullptr, g_p.landMap[0].srv.Get(),
          count == 2 ? g_p.landMap[1].srv.Get() : nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
          s.outer.depth.Get(), count == 2 ? s.focus.depth.Get() : nullptr});
    ++g_st.drawn;
    g_st.withFocus += count == 2;
    g_st.checked += before >= 0;
    g_st.withFlow += flow;
    g_st.focusReduced += reduced;
    return true;
}

void ForgetViews() {
    for (CachedView& v : g_p.views) v = CachedView{};
}

Stats GetStats() { return g_st; }

void Release() {
    fgflow::Release();
    g_p = Pipeline{};
    g_st.bytes = 0;
    g_failLogs = 0;
}

}  // namespace qvfr::fgwarp
