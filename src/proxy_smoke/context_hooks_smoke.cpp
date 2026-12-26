// qvfr_proxy_smoke --context-hooks: hooks on every method of context_methods.h of a WARP device's context while its
// multithread protection goes on and off (context_hooks.h). With the protection the detours must see the same calls as
// without it: one per call, also right after a Flush, and the calls Direct3D itself makes to set its state again after
// SwapDeviceContextState.
#include <windows.h>

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <thread>
#include <vector>

#include "context_hooks.h"
#include "context_methods.h"
#include "hooks.h"
#include "smoke_device.h"

using Microsoft::WRL::ComPtr;

bool SmokeProtect(ID3D11DeviceContext* ctx) {
    if (!g_smokeProtect) return true;
    ComPtr<ID3D11Multithread> mt;
    if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&mt)))) return false;
    mt->SetMultithreadProtected(TRUE);
    qvfr::ctxhooks::Follow(ctx);
    const qvfr::ctxhooks::TestState t = qvfr::ctxhooks::TestGet();
    const bool ok = t.on && t.hooks && t.second == t.hooks;
    printf("Multithread protection on: %zu of %zu hooks have their second one%s\n", t.second, t.hooks,
           ok ? "" : " FAILED");
    return ok;
}

namespace {

constexpr int kSlots = 134;
int g_calls[kSlots];
void* g_original[kSlots];
thread_local bool t_count = false;

// How deep detours run inside each other, and what they call on the context by themselves.
constexpr int kMaxDepth = 40;
thread_local int t_depth = 0;
int g_deepest = 0;
thread_local void (*t_inner)(ID3D11DeviceContext*) = nullptr;  // of the drawing thread
struct Depth {
    Depth() {
        if (++t_depth > g_deepest) g_deepest = t_depth;
    }
    ~Depth() { --t_depth; }
};

template <int Slot, class R, class... A>
R STDMETHODCALLTYPE Detour(ID3D11DeviceContext* c, A... a) {
    if (t_count) ++g_calls[Slot];
    Depth depth;
    if (t_depth > kMaxDepth) return R();  // without end: counted, not run
    if (t_inner) t_inner(c);
    return ((R(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, A...))g_original[Slot])(c, a...);
}

struct Method {
    int slot;
    const char* name;
    void* detour;
};

template <int Slot, class R, class C, class... A>
Method Make(const char* name, R (STDMETHODCALLTYPE C::*)(A...)) {
    return {Slot, name, (void*)&Detour<Slot, R, A...>};
}

const Method kMethods[] = {
#define X(slot, name) Make<slot>(#name, &ID3D11DeviceContext1::name),
    QVFR_CONTEXT_METHODS(X)
#undef X
};
constexpr size_t kMethodCount = std::size(kMethods);

const char kHlsl[] =
    "cbuffer B : register(b0) { float4 q; } Texture2D t : register(t0); SamplerState s : register(s0);"
    "float4 VS(uint i : SV_VertexID) : SV_Position { return float4(i & 1, i >> 1, 0, 1) + q; }"
    "float4 PS(float4 p : SV_Position) : SV_Target { return t.Sample(s, p.xy) + q; }";

struct Scene {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11DeviceContext1> c1;
    ComPtr<ID3D11DeviceContext> deferred;
    ComPtr<ID3DDeviceContextState> state, detourState;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Texture2D> a, b, ms, depth, uint, mips;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> srv, mipSrv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Buffer> cb, ib, args;
};
Scene g_s;

ComPtr<ID3D11Texture2D> Texture(DXGI_FORMAT f, UINT bind, UINT samples = 1, UINT mips = 1, UINT misc = 0) {
    const D3D11_TEXTURE2D_DESC d{64, 64, mips, 1, f, {samples, 0}, D3D11_USAGE_DEFAULT, bind, 0, misc};
    ComPtr<ID3D11Texture2D> t;
    g_s.dev->CreateTexture2D(&d, nullptr, &t);
    return t;
}

bool MakeScene() {
    Scene& s = g_s;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &s.dev, nullptr,
                                 &s.ctx)) ||
        FAILED(s.ctx.As(&s.c1)))
        return false;
    ComPtr<ID3D11Device1> dev1;
    s.dev.As(&dev1);
    const D3D_FEATURE_LEVEL level = s.dev->GetFeatureLevel();
    ComPtr<ID3DBlob> vs, ps;
    D3DCompile(kHlsl, sizeof(kHlsl) - 1, nullptr, nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, nullptr);
    D3DCompile(kHlsl, sizeof(kHlsl) - 1, nullptr, nullptr, nullptr, "PS", "ps_5_0", 0, 0, &ps, nullptr);
    if (!vs || !ps || !dev1) return false;
    bool ok = SUCCEEDED(dev1->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr,
                                                       &s.state)) &&
              SUCCEEDED(dev1->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr,
                                                       &s.detourState)) &&
              SUCCEEDED(s.dev->CreateDeferredContext(0, &s.deferred)) &&
              SUCCEEDED(s.dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &s.vs)) &&
              SUCCEEDED(s.dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &s.ps));
    constexpr UINT kColor = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    s.a = Texture(DXGI_FORMAT_R8G8B8A8_UNORM, kColor);
    s.b = Texture(DXGI_FORMAT_R8G8B8A8_UNORM, kColor);
    s.ms = Texture(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, 4);
    s.depth = Texture(DXGI_FORMAT_D24_UNORM_S8_UINT, D3D11_BIND_DEPTH_STENCIL);
    s.uint = Texture(DXGI_FORMAT_R32_UINT, D3D11_BIND_UNORDERED_ACCESS);
    s.mips = Texture(DXGI_FORMAT_R8G8B8A8_UNORM, kColor, 1, 0, D3D11_RESOURCE_MISC_GENERATE_MIPS);
    if (!ok || !s.a || !s.b || !s.ms || !s.depth || !s.uint || !s.mips) return false;
    D3D11_SAMPLER_DESC sd{};
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    D3D11_BUFFER_DESC cb{256, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    D3D11_BUFFER_DESC ib{256, D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
    D3D11_BUFFER_DESC args{64, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 0};
    const uint8_t zero[256] = {};
    const D3D11_SUBRESOURCE_DATA init{zero, 0, 0};
    return SUCCEEDED(s.dev->CreateRenderTargetView(s.a.Get(), nullptr, &s.rtv)) &&
           SUCCEEDED(s.dev->CreateShaderResourceView(s.b.Get(), nullptr, &s.srv)) &&
           SUCCEEDED(s.dev->CreateShaderResourceView(s.mips.Get(), nullptr, &s.mipSrv)) &&
           SUCCEEDED(s.dev->CreateDepthStencilView(s.depth.Get(), nullptr, &s.dsv)) &&
           SUCCEEDED(s.dev->CreateUnorderedAccessView(s.uint.Get(), nullptr, &s.uav)) &&
           SUCCEEDED(s.dev->CreateSamplerState(&sd, &s.sampler)) && SUCCEEDED(s.dev->CreateBuffer(&cb, &init, &s.cb)) &&
           SUCCEEDED(s.dev->CreateBuffer(&ib, &init, &s.ib)) && SUCCEEDED(s.dev->CreateBuffer(&args, &init, &s.args));
}

void Call(int slot) {
    Scene& s = g_s;
    ID3D11DeviceContext1* c = s.c1.Get();
    const float color[4] = {};
    const UINT values[4] = {}, first = 0, count = 16;
    const D3D11_VIEWPORT vp{0, 0, 64, 64, 0, 1};
    switch (slot) {
        case 7: c->VSSetConstantBuffers(0, 1, s.cb.GetAddressOf()); break;
        case 8: c->PSSetShaderResources(0, 1, s.srv.GetAddressOf()); break;
        case 9: c->PSSetShader(s.ps.Get(), nullptr, 0); break;
        case 10: c->PSSetSamplers(0, 1, s.sampler.GetAddressOf()); break;
        case 11: c->VSSetShader(s.vs.Get(), nullptr, 0); break;
        case 12: c->DrawIndexed(3, 0, 0); break;
        case 13: c->Draw(3, 0); break;
        case 14: {
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(c->Map(s.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                memset(m.pData, 0, 256);
                c->Unmap(s.cb.Get(), 0);
            }
            break;
        }
        case 16: c->PSSetConstantBuffers(0, 1, s.cb.GetAddressOf()); break;
        case 17: c->IASetInputLayout(nullptr); break;
        case 20: c->DrawIndexedInstanced(3, 1, 0, 0, 0); break;
        case 21: c->DrawInstanced(3, 1, 0, 0); break;
        case 25: c->VSSetShaderResources(0, 1, s.srv.GetAddressOf()); break;
        case 31: c->GSSetShaderResources(0, 1, s.srv.GetAddressOf()); break;
        case 33: c->OMSetRenderTargets(1, s.rtv.GetAddressOf(), s.dsv.Get()); break;
        case 34:
            c->OMSetRenderTargetsAndUnorderedAccessViews(1, s.rtv.GetAddressOf(), s.dsv.Get(), 1, 0, nullptr, nullptr);
            break;
        case 38: c->DrawAuto(); break;
        case 39: c->DrawIndexedInstancedIndirect(s.args.Get(), 0); break;
        case 40: c->DrawInstancedIndirect(s.args.Get(), 0); break;
        case 41: c->Dispatch(1, 1, 1); break;
        case 44: c->RSSetViewports(1, &vp); break;
        case 46: c->CopySubresourceRegion(s.b.Get(), 0, 0, 0, 0, s.a.Get(), 0, nullptr); break;
        case 47: c->CopyResource(s.b.Get(), s.a.Get()); break;
        case 50: c->ClearRenderTargetView(s.rtv.Get(), color); break;
        case 51: c->ClearUnorderedAccessViewUint(s.uav.Get(), values); break;
        case 52: c->ClearUnorderedAccessViewFloat(s.uav.Get(), color); break;
        case 53: c->ClearDepthStencilView(s.dsv.Get(), D3D11_CLEAR_DEPTH, 1, 0); break;
        case 54: c->GenerateMips(s.mipSrv.Get()); break;
        case 57: c->ResolveSubresource(s.b.Get(), 0, s.ms.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM); break;
        case 58: {
            t_count = false;  // only the replay counts, not the recording
            s.deferred->Draw(3, 0);
            ComPtr<ID3D11CommandList> list;
            s.deferred->FinishCommandList(FALSE, &list);
            t_count = true;
            if (list) c->ExecuteCommandList(list.Get(), TRUE);
            break;
        }
        case 67: c->CSSetShaderResources(0, 1, s.srv.GetAddressOf()); break;
        case 68: c->CSSetUnorderedAccessViews(0, 1, s.uav.GetAddressOf(), nullptr); break;
        case 119: c->VSSetConstantBuffers1(0, 1, s.cb.GetAddressOf(), &first, &count); break;
        case 123: c->PSSetConstantBuffers1(0, 1, s.cb.GetAddressOf(), &first, &count); break;
    }
}

void Setup() {
    for (int slot : {33, 44, 11, 9, 10, 8, 7, 16, 17}) Call(slot);
    g_s.ctx->IASetIndexBuffer(g_s.ib.Get(), DXGI_FORMAT_R16_UINT, 0);
    g_s.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}

// What every detour saw: each method in each situation, as the counts of all detours for that one call.
enum Situation {
    Plain,
    AfterFlush,
    AfterClearState,
    InSwappedState,
    InSwappedStateLater,
    AfterSwapBack,
    FlushThenSwap,
    FlushThenSwapBack,
    kSituations
};
using Record = std::vector<int>;

Record Run() {
    Record out;
    ID3D11DeviceContext* c = g_s.ctx.Get();
    for (int situation = 0; situation < kSituations; ++situation) {
        for (const Method& m : kMethods) {
            ComPtr<ID3DDeviceContextState> before;
            Setup();
            if (situation == AfterFlush) c->Flush();
            if (situation == AfterClearState) c->ClearState();
            const bool back = situation == AfterSwapBack || situation == FlushThenSwapBack;
            if (situation == FlushThenSwap) c->Flush();
            if (situation >= InSwappedState) g_s.c1->SwapDeviceContextState(g_s.state.Get(), &before);
            if (situation == InSwappedStateLater || back) Setup();
            if (back) {
                if (situation == FlushThenSwapBack) c->Flush();
                g_s.c1->SwapDeviceContextState(before.Get(), nullptr);
                before.Reset();
            }
            memset(g_calls, 0, sizeof(g_calls));
            t_count = true;
            Call(m.slot);
            t_count = false;
            for (const Method& n : kMethods) out.push_back(g_calls[n.slot]);
            if (before) g_s.c1->SwapDeviceContextState(before.Get(), nullptr);
        }
    }
    return out;
}

// How many of the calls were seen (their own detour ran).
int Seen(const Record& r) {
    int seen = 0;
    for (size_t i = 0; i < r.size(); i += kMethodCount) seen += r[i + (i / kMethodCount) % kMethodCount] > 0;
    return seen;
}

int Different(const Record& a, const Record& b) {
    int n = 0;
    for (size_t i = 0; i < a.size(); i += kMethodCount)
        n += !std::equal(a.begin() + i, a.begin() + i + kMethodCount, b.begin() + i);
    return n;
}

double NsPerCall(int slot, int n) {
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    for (int i = 0; i < n; ++i) Call(slot);
    QueryPerformanceCounter(&b);
    return (b.QuadPart - a.QuadPart) * 1e9 / f.QuadPart / n;
}

}  // namespace

int RunContextHooks() {
    namespace ch = qvfr::ctxhooks;
    setvbuf(stdout, nullptr, _IONBF, 0);  // a stack overflow in here must not take the lines before it along
    ComPtr<ID3D11Multithread> mt;
    if (!MakeScene() || FAILED(g_s.ctx.As(&mt)) || !qvfr::hooks::Init()) {
        printf("Context hooks check FAILED: no WARP device, test objects or hooks\n");
        return 2;
    }
    ID3D11DeviceContext* ctx = g_s.ctx.Get();
    const int total = (int)kMethodCount * kSituations;
    int bad = 0;
    Record off;
    auto check = [&](const char* what, bool ok, const Record& r) {
        printf("  %-58s %s (%d of %d calls seen)\n", what, ok ? "ok" : "FAILED", Seen(r), total);
        if (!ok && r.size() == off.size()) {
            int shown = 0;
            for (size_t i = 0; i < r.size() && shown < 12; ++i)
                if (r[i] != off[i]) {
                    const size_t call = i / kMethodCount;
                    printf("    situation %zu, %s: %s ran %d times (without the protection %d)\n", call / kMethodCount,
                           kMethods[call % kMethodCount].name, kMethods[i % kMethodCount].name, r[i], off[i]);
                    ++shown;
                }
        }
        bad += !ok;
    };
    for (ID3DDeviceContextState* other : {g_s.state.Get(), g_s.detourState.Get()}) {
        ComPtr<ID3DDeviceContextState> before;  // these need a topology and shaders before a draw
        g_s.c1->SwapDeviceContextState(other, &before);
        Setup();
        g_s.c1->SwapDeviceContextState(before.Get(), nullptr);
    }
    Setup();
    NsPerCall(10, 200000);
    const double bare = NsPerCall(10, 200000);
    mt->SetMultithreadProtected(TRUE);
    NsPerCall(10, 200000);
    const double bareLock = NsPerCall(10, 200000);
    mt->SetMultithreadProtected(FALSE);  // and the hooks right after it: the vtable holds other functions for one call
    // The last methods are hooked while the protection is on: a module switched on later in the game.
    bool made = true;
    for (size_t i = 0; i < kMethodCount; ++i) {
        if (i == kMethodCount / 2) mt->SetMultithreadProtected(TRUE);
        const Method& m = kMethods[i];
        made = made && ch::Create(g_s.c1.Get(), m.slot, m.detour, &g_original[m.slot], m.name);
    }
    mt->SetMultithreadProtected(FALSE);
    if (!made) {
        printf("Context hooks check FAILED: hooks not installed\n");
        return 3;
    }
    Run();  // the first calls also fill the other state
    off = Run();
    Record again = Run();
    check("the same calls a second time", !Different(again, off), again);
    check("without the protection", Seen(off) == total, off);
    const double hooked = NsPerCall(10, 200000);

    // Draws whose detour works in a state of its own and puts the game's back, as DLSS does; with the protection another
    // thread works on the same context too, as Windows Graphics Capture's.
    auto drawAsWithDlss = [&](bool secondThread) {
        std::atomic<bool> stop = !secondThread;
        std::thread other([&] {
            int n = 0;
            while (!stop) {
                const D3D11_BOX box{0, 0, 0, 8, 8, 1};
                g_s.ctx->CopySubresourceRegion(g_s.mips.Get(), 0, 0, 0, 0, g_s.a.Get(), 0, &box);
                if (++n % 4 == 0) {  // under the lock: the drawing thread must not draw with this state
                    mt->Enter();
                    ComPtr<ID3DDeviceContextState> p;
                    g_s.c1->SwapDeviceContextState(g_s.detourState.Get(), &p);
                    g_s.c1->SwapDeviceContextState(p.Get(), nullptr);
                    mt->Leave();
                }
                g_s.ctx->Flush();
            }
        });
        g_deepest = 0;
        t_inner = [](ID3D11DeviceContext* c) {
            if (t_depth > 1) return;
            ComPtr<ID3DDeviceContextState> p;
            g_s.c1->SwapDeviceContextState(g_s.detourState.Get(), &p);
            const D3D11_VIEWPORT v{0, 0, 64, 64, 0, 1};
            c->VSSetShader(g_s.vs.Get(), nullptr, 0);
            c->RSSetViewports(1, &v);
            c->OMSetRenderTargets(1, g_s.rtv.GetAddressOf(), nullptr);
            c->PSSetShader(g_s.ps.Get(), nullptr, 0);
            c->Draw(3, 0);
            g_s.c1->SwapDeviceContextState(p.Get(), nullptr);
        };
        for (int i = 0; i < 20000; ++i) {
            Call(33);
            Call(9);
            Call(10);
            Call(13);
            Call(14);
        }
        t_inner = nullptr;
        stop = true;
        other.join();
        const int deepest = g_deepest;
        printf("  %-58s %s (deepest %d)\n",
               secondThread ? "state swaps in the detours, a second thread on the context" : "state swaps in the detours",
               deepest < 8 ? "ok" : "FAILED", deepest);
        bad += deepest >= 8;
    };
    drawAsWithDlss(false);
    const Record offAfter = Run();

    mt->SetMultithreadProtected(TRUE);
    Record r = Run();
    check("protection on, not followed yet: calls are missed", Seen(r) < total && !ch::Sees(ctx, 13), r);
    ch::Follow(ctx);
    const ch::TestState t = ch::TestGet();
    r = Run();
    check("protection on, followed: as without it", !Different(r, off) && t.on && t.second == kMethodCount, r);
    for (int i = 0; i < 100; ++i) ch::Follow(ctx);
    r = Run();
    check("the same after 100 more frames", !Different(r, off) && ch::TestGet().on && ch::Sees(ctx, 13), r);
    const double followed = NsPerCall(10, 200000);

    // The originals called by a detour right after the state changed: Direct3D may set the state again through the
    // detours, but that must end there.
    using VpFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
    using PsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT);
    {
        const D3D11_VIEWPORT vp{0, 0, 32, 32, 0, 1};
        ComPtr<ID3DDeviceContextState> before;
        g_deepest = 0;
        g_s.c1->SwapDeviceContextState(g_s.detourState.Get(), &before);
        ((VpFn)g_original[44])(ctx, 1, &vp);
        g_s.c1->SwapDeviceContextState(before.Get(), nullptr);
        ((PsFn)g_original[9])(ctx, nullptr, nullptr, 0);
        before.Reset();
        g_s.c1->SwapDeviceContextState(g_s.detourState.Get(), &before);
        UINT n = 1;
        D3D11_VIEWPORT is{};
        ctx->RSGetViewports(&n, &is);
        g_s.c1->SwapDeviceContextState(before.Get(), nullptr);
        ComPtr<ID3D11PixelShader> ps;
        ctx->PSGetShader(&ps, nullptr, nullptr);
        const bool kept = n == 1 && is.Width == 32 && !ps;
        printf("  %-58s %s (deepest %d, the state %s)\n", "originals right after a state swap",
               g_deepest <= 2 && kept ? "ok" : "FAILED", g_deepest, kept ? "kept" : "LOST");
        bad += g_deepest > 2 || !kept;
        Setup();
        // The same from inside the detours, which run again while Direct3D sets the state.
        t_inner = [](ID3D11DeviceContext* c) {
            ComPtr<ID3DDeviceContextState> p;
            if (t_depth > 2) return;
            g_s.c1->SwapDeviceContextState(g_s.detourState.Get(), &p);
            const D3D11_VIEWPORT v{0, 0, 64, 64, 0, 1};
            ((VpFn)g_original[44])(c, 1, &v);
            g_s.c1->SwapDeviceContextState(p.Get(), nullptr);
        };
        g_deepest = 0;
        for (int slot : {33, 9, 10, 13, 14}) Call(slot);
        t_inner = nullptr;
        printf("  %-58s %s (deepest %d)\n", "state swaps inside the detours", g_deepest < 8 ? "ok" : "FAILED", g_deepest);
        bad += g_deepest >= 8;
    }

    drawAsWithDlss(true);
    ComPtr<ID3D11ShaderResourceView> kept;
    ctx->CSGetShaderResources(0, 1, &kept);
    printf("  %-58s %s\n", "a binding from before it is still there", kept ? "ok" : "FAILED");
    bad += !kept;
    r = Run();
    check("the calls after it: as without the protection", !Different(r, offAfter), r);

    mt->SetMultithreadProtected(FALSE);
    r = Run();
    check("protection off, not followed yet", !Different(r, off), r);
    ch::Follow(ctx);
    r = Run();
    check("protection off, followed", !Different(r, off) && !ch::TestGet().on, r);
    mt->SetMultithreadProtected(TRUE);
    ch::Follow(ctx);
    r = Run();
    check("on a second time", !Different(r, off) && ch::TestGet().on, r);

    qvfr::hooks::DisableAll();
    ch::Follow(ctx);
    r = Run();
    check("every hook off (VR_Shutdown): nothing is seen", Seen(r) == 0, r);
    mt->SetMultithreadProtected(FALSE);
    ch::Follow(ctx);
    qvfr::hooks::EnableAll();
    ch::Follow(ctx);
    r = Run();
    check("hooks on again, the protection went off in between", !Different(r, off) && !ch::TestGet().on, r);

    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    for (int i = 0; i < 100000; ++i) ch::Follow(ctx);
    QueryPerformanceCounter(&b);
    printf("  Follow without the protection: %.0f ns per frame\n", (b.QuadPart - a.QuadPart) * 1e9 / f.QuadPart / 100000);
    printf("  PSSetSamplers: %.1f ns, hooked %.1f ns; with the protection %.1f ns, hooked %.1f ns\n", bare, hooked, bareLock,
           followed);
    const HRESULT lost = g_s.dev->GetDeviceRemovedReason();
    printf("Context hooks check %s: %d checks failed, device 0x%08lX\n", bad ? "FAILED" : "OK", bad, (unsigned long)lost);
    return bad ? 4 : 0;
}
