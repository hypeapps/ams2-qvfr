#include "framegen_inputs.h"

#include <d3d11_1.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "framegen_inputs_cs.h"  // kFramegenInputsCS (fxc from shaders/framegen_inputs.hlsl)

namespace qvfr::fginputs {

namespace {

using Microsoft::WRL::ComPtr;

struct Params {
    uint32_t size[2];
    float nearM;
    float farM;  // 0: from the far buffer
};
static_assert(sizeof(Params) == 16, "cbuffer layout");

struct Out {
    ComPtr<ID3D11Texture2D> motion, depth;
    ComPtr<ID3D11ShaderResourceView> motionSrv, depthSrv;
    ComPtr<ID3D11UnorderedAccessView> motionUav, depthUav;
    UINT w = 0, h = 0;
    double terms[2] = {};
    float jitter[2] = {};
    uint64_t frame = 0;       // the frame it was made in (0: never)
    uint64_t freshFrame = 0;  // the submitted frame it is fresh for
    bool gap = false;         // not made in the frame before
};

// Our views of the engine's textures. They keep the textures alive, so an unused one goes after kIdleFrames.
struct InView {
    ID3D11Texture2D* tex = nullptr;  // compared only (the view holds it)
    UINT slice = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11ShaderResourceView> srv;
    uint64_t used = 0;
};
constexpr int kInViews = 16;
constexpr uint64_t kIdleFrames = 30;

LogFn g_log = nullptr;
std::atomic<uint32_t> g_users{0};
ID3D11Device* g_dev = nullptr;  // compared only; the resources below belong to it
ComPtr<ID3D11ComputeShader> g_cs;
ComPtr<ID3D11Buffer> g_cb;
Params g_cbNow{};
bool g_shaderFailed = false;
Out g_out[kViews];
InView g_in[kInViews];
uint64_t g_frame = 0;      // BeginFrame
uint64_t g_submitted = 0;  // the frame of the last EndFrame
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

bool Fail(int view, const char* why) {
    ++g_st.failed;
    if (g_failLogs < 4) {
        ++g_failLogs;
        Say("Frame generation inputs: view %d not made: %s", view, why);
    }
    return false;
}

void DropDevice() {
    g_cs.Reset();
    g_cb.Reset();
    g_cbNow = {};
    g_shaderFailed = false;
    for (Out& o : g_out) o = Out{};
    for (InView& v : g_in) v = InView{};
    g_st.bytes = 0;
    g_dev = nullptr;
}

bool EnsureShader() {
    if (g_cs) return true;
    if (g_shaderFailed) return false;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(Params);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (SUCCEEDED(g_dev->CreateComputeShader(kFramegenInputsCS, sizeof(kFramegenInputsCS), nullptr, &g_cs)) &&
        SUCCEEDED(g_dev->CreateBuffer(&bd, nullptr, &g_cb)))
        return true;
    g_cs.Reset();
    g_shaderFailed = true;
    return false;
}

bool MakeTex(UINT w, UINT h, DXGI_FORMAT fmt, ComPtr<ID3D11Texture2D>& t, ComPtr<ID3D11ShaderResourceView>& s,
             ComPtr<ID3D11UnorderedAccessView>& u) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    return SUCCEEDED(g_dev->CreateTexture2D(&d, nullptr, &t)) &&
           SUCCEEDED(g_dev->CreateShaderResourceView(t.Get(), nullptr, &s)) &&
           SUCCEEDED(g_dev->CreateUnorderedAccessView(t.Get(), nullptr, &u));
}

uint64_t Bytes(UINT w, UINT h) { return (uint64_t)w * h * 8; }  // R16G16 and R32

// Another size makes the view's textures again; the frames before no longer count.
bool EnsureOut(Out& o, UINT w, UINT h) {
    if (o.motion && o.w == w && o.h == h) return true;
    g_st.bytes -= Bytes(o.w, o.h);
    o = Out{};
    if (!MakeTex(w, h, DXGI_FORMAT_R16G16_FLOAT, o.motion, o.motionSrv, o.motionUav) ||
        !MakeTex(w, h, DXGI_FORMAT_R32_FLOAT, o.depth, o.depthSrv, o.depthUav)) {
        o = Out{};
        return false;
    }
    o.w = w;
    o.h = h;
    g_st.bytes += Bytes(w, h);
    return true;
}

ID3D11ShaderResourceView* ViewOf(ID3D11Texture2D* tex, UINT slice, DXGI_FORMAT fmt) {
    InView* old = &g_in[0];
    for (InView& v : g_in) {
        if (v.srv && v.tex == tex && v.slice == slice && v.fmt == fmt) {
            v.used = g_frame;
            return v.srv.Get();
        }
        if (!v.srv ? old->srv != nullptr : old->srv && v.used < old->used) old = &v;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    d.Texture2DArray = {0, 1, slice, 1};
    ComPtr<ID3D11ShaderResourceView> s;
    if (FAILED(g_dev->CreateShaderResourceView(tex, &d, &s))) return nullptr;
    old->tex = tex;
    old->slice = slice;
    old->fmt = fmt;
    old->srv = s;
    old->used = g_frame;
    return s.Get();
}

const char* CheckTexture(ID3D11Texture2D* t, UINT slice, UINT w, UINT h, DXGI_FORMAT typed, DXGI_FORMAT typeless) {
    if (!t) return "a texture is missing";
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    if (d.SampleDesc.Count != 1) return "multisampled";
    if (d.Format != typed && d.Format != typeless) return "another format";
    if (d.Width < w || d.Height < h) return "smaller than the view's render";
    if (slice >= d.ArraySize) return "no such slice";
    if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE)) return "not readable by a shader";
    return nullptr;
}

// What the pass changes in the pipeline, kept around it. The engine binds constant buffers with offsets.
struct Saved {
    ComPtr<ID3D11DeviceContext1> c1;
    ID3D11ComputeShader* cs = nullptr;
    ID3D11ClassInstance* inst[256] = {};
    UINT nInst = 256;
    ID3D11Buffer* cb[2] = {};
    UINT first[2] = {}, num[2] = {};
    ID3D11ShaderResourceView* srv[2] = {};
    ID3D11UnorderedAccessView* uav[2] = {};
    explicit Saved(ID3D11DeviceContext* c) {
        c->QueryInterface(IID_PPV_ARGS(&c1));
        c->CSGetShader(&cs, inst, &nInst);
        if (c1)
            c1->CSGetConstantBuffers1(0, 2, cb, first, num);
        else
            c->CSGetConstantBuffers(0, 2, cb);
        c->CSGetShaderResources(0, 2, srv);
        c->CSGetUnorderedAccessViews(0, 2, uav);
    }
    void Restore(ID3D11DeviceContext* c) {
        ID3D11ShaderResourceView* none[2] = {};
        const UINT keep[2] = {(UINT)-1, (UINT)-1};
        c->CSSetShaderResources(0, 2, none);
        c->CSSetUnorderedAccessViews(0, 2, uav, keep);
        c->CSSetShaderResources(0, 2, srv);
        for (UINT i = 0; i < 2; ++i) {
            if (c1 && cb[i] && num[i])
                c1->CSSetConstantBuffers1(i, 1, &cb[i], &first[i], &num[i]);
            else
                c->CSSetConstantBuffers(i, 1, &cb[i]);
        }
        c->CSSetShader(cs, inst, nInst);
        auto rel = [](auto* p) {
            if (p) p->Release();
        };
        rel(cs);
        for (UINT i = 0; i < nInst; ++i) rel(inst[i]);
        for (auto* b : cb) rel(b);
        for (auto* v : srv) rel(v);
        for (auto* v : uav) rel(v);
    }
};

}  // namespace

void SetLog(LogFn fn) { g_log = fn; }

void Request(User who, bool on) {
    const uint32_t was = g_users.load();
    const uint32_t now = on ? was | who : was & ~(uint32_t)who;
    if (now == was) return;
    g_users = now;
    if (!now) Release();
}

bool Wanted() { return g_users.load(std::memory_order_relaxed) != 0; }

void BeginFrame() {
    if (!Wanted()) return;
    ++g_frame;
    for (InView& v : g_in)
        if (v.srv && g_frame - v.used > kIdleFrames) v = InView{};
}

bool Make(ID3D11DeviceContext* c, int view, const Source& s) {
    if (!Wanted() || !g_frame || !c || view < 0 || view >= kViews) return false;
    if (!s.width || !s.height || !(s.farBuffer || s.farM > 0) || !(s.nearM > 0)) return Fail(view, "no size or depth range");
    if (const char* why = CheckTexture(s.motion, s.motionSlice, s.width, s.height, DXGI_FORMAT_R16G16_FLOAT,
                                       DXGI_FORMAT_R16G16_TYPELESS)) {
        char buf[96];
        snprintf(buf, sizeof(buf), "motion vectors: %s", why);
        return Fail(view, buf);
    }
    if (const char* why = CheckTexture(s.depth, s.depthSlice, s.width, s.height, DXGI_FORMAT_R32_FLOAT,
                                       DXGI_FORMAT_R32_TYPELESS)) {
        char buf[96];
        snprintf(buf, sizeof(buf), "depth: %s", why);
        return Fail(view, buf);
    }
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    if (dev.Get() != g_dev) {
        DropDevice();
        g_dev = dev.Get();
    }
    if (!EnsureShader()) return Fail(view, "the compute shader could not be made");
    Out& o = g_out[view];
    if (!EnsureOut(o, s.width, s.height)) return Fail(view, "the textures could not be made");
    ID3D11ShaderResourceView* in[2] = {ViewOf(s.motion, s.motionSlice, DXGI_FORMAT_R16G16_FLOAT),
                                       ViewOf(s.depth, s.depthSlice, DXGI_FORMAT_R32_FLOAT)};
    if (!in[0] || !in[1]) return Fail(view, "no shader view of the engine's textures");

    const Params p{{s.width, s.height}, s.nearM, s.farBuffer ? 0 : s.farM};
    if (memcmp(&p, &g_cbNow, sizeof(p))) {
        c->UpdateSubresource(g_cb.Get(), 0, nullptr, &p, 0, 0);
        g_cbNow = p;
    }
    Saved keep(c);
    ID3D11Buffer* cb[2] = {g_cb.Get(), s.farBuffer};
    ID3D11UnorderedAccessView* out[2] = {o.motionUav.Get(), o.depthUav.Get()};
    ID3D11UnorderedAccessView* none[2] = {};
    c->CSSetShader(g_cs.Get(), nullptr, 0);
    c->CSSetConstantBuffers(0, 2, cb);
    c->CSSetUnorderedAccessViews(0, 2, none, nullptr);  // an engine texture may still be bound here for writing
    c->CSSetShaderResources(0, 2, in);
    c->CSSetUnorderedAccessViews(0, 2, out, nullptr);
    c->Dispatch((s.width + 7) / 8, (s.height + 7) / 8, 1);
    c->CSSetUnorderedAccessViews(0, 2, none, nullptr);
    keep.Restore(c);

    if (o.frame != g_frame) o.gap = !o.frame || o.frame + 1 != g_frame;
    o.frame = g_frame;
    o.freshFrame = 0;
    o.terms[0] = 0;
    o.terms[1] = s.nearM;
    o.jitter[0] = s.jitter[0];
    o.jitter[1] = s.jitter[1];
    ++g_st.made[view];
    return true;
}

void EndFrame(bool cut) {
    if (!Wanted() || !g_frame || g_submitted == g_frame) return;
    g_submitted = g_frame;
    ++g_st.frames;
    for (int v = 0; v < kViews; ++v) {
        Out& o = g_out[v];
        if (o.frame != g_frame) {
            ++g_st.missing[v];
        } else if (o.gap) {
            ++g_st.gap[v];
        } else if (cut) {
            ++g_st.cut[v];
        } else {
            o.freshFrame = g_frame;
            ++g_st.fresh[v];
        }
    }
}

bool Get(int view, View& out) {
    out = View{};
    if (view < 0 || view >= kViews || !Wanted()) return false;
    const Out& o = g_out[view];
    if (!o.motion || !o.frame) return false;
    out.motion = o.motionSrv.Get();
    out.depth = o.depthSrv.Get();
    out.width = out.viewWidth = o.w;
    out.height = out.viewHeight = o.h;
    out.depthTerms[0] = o.terms[0];
    out.depthTerms[1] = o.terms[1];
    out.fresh = g_submitted && o.freshFrame == g_submitted ? 1 : 0;
    out.headRemoved = 0;
    out.jitter[0] = o.jitter[0];
    out.jitter[1] = o.jitter[1];
    return true;
}

Stats GetStats() { return g_st; }

void Release() {
    DropDevice();
    g_frame = g_submitted = 0;
    g_failLogs = 0;
}

}  // namespace qvfr::fginputs
