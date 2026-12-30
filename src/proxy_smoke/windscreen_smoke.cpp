// --windscreen-depth: the windscreen glass's depth (shaders/windscreen.hlsl CSDilate) on a real D3D11 device, without
// SteamVR and without the proxy DLL. 64 x 48, a viewport at (4, 3) of 56 x 40, radius 1 and 2. Checks:
// - in the viewport the ring within the radius around a near square made far, its inside left near;
// - outside the viewport and in the other slice the depth as it was;
// - the debug layer stays quiet.
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include "clones.h"
#include "windscreen.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "windscreen_dilate_cs.h"  // kWindscreenDilateCS

namespace {

constexpr UINT kW = 64, kH = 48, kX0 = 4, kY0 = 3, kVW = 56, kVH = 40;

template <class T>
void Rel(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

}  // namespace

int RunWindscreenDepth() {
    printf("Windscreen glass depth smoke (CSDilate, %ux%u, viewport %u,%u %ux%u)\n", kW, kH, kX0, kY0, kVW, kVH);
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    const bool debugLayer = SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                                        D3D11_CREATE_DEVICE_DEBUG, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                                        nullptr, &ctx));
    if (!debugLayer && FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                                D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        printf("D3D11CreateDevice failed\n");
        return 1;
    }
    ID3D11InfoQueue* info = nullptr;
    if (debugLayer) dev->QueryInterface(__uuidof(ID3D11InfoQueue), (void**)&info);
    int failures = 0;
    // The glass's depth (CSDilate), as windscreen.cpp makes it: slice 1 of a two-slice D32 array holds a near square
    // (0.3) on the far plane (1.0) inside the viewport (4, 3, 56 x 40) and 0.7 outside it; slice 0 holds 0.2. The copy
    // goes into the unordered-access texture (other slices kept), the shader writes slice 1, the result is copied into a
    // depth-stencil texture and read back. Radius 1 and 2. Expected: in the viewport the ring within the radius around
    // the square far, its inside near; outside the viewport and in slice 0 the depth as it was.
    for (int radius = 1; radius <= 2; ++radius) {
        constexpr UINT kSq0 = 20, kSq1 = 35;  // the square, inclusive
        auto isNear = [&](int x, int y) { return x >= (int)kSq0 && x <= (int)kSq1 && y >= (int)kSq0 && y <= (int)kSq1; };
        auto inVp = [&](UINT x, UINT y) { return x >= kX0 && x < kX0 + kVW && y >= kY0 && y < kY0 + kVH; };
        std::vector<float> src((size_t)kW * kH * 2, 0.2f);
        for (UINT y = 0; y < kH; ++y)
            for (UINT x = 0; x < kW; ++x)
                src[(size_t)kW * kH + (size_t)y * kW + x] = !inVp(x, y) ? 0.7f : isNear((int)x, (int)y) ? 0.3f : 1.0f;
        D3D11_TEXTURE2D_DESC d{};
        d.Width = kW;
        d.Height = kH;
        d.MipLevels = 1;
        d.ArraySize = 2;
        d.Format = DXGI_FORMAT_R32_TYPELESS;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_TEXTURE2D_DESC md = d;
        md.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        D3D11_TEXTURE2D_DESC w = d;
        w.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        D3D11_TEXTURE2D_DESC sd = d;
        sd.BindFlags = 0;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        D3D11_SUBRESOURCE_DATA si[2] = {{src.data(), kW * 4, 0}, {src.data() + (size_t)kW * kH, kW * 4, 0}};
        ID3D11Texture2D *st = nullptr, *mt = nullptr, *dt = nullptr, *rb = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        ID3D11UnorderedAccessView* uav = nullptr;
        ID3D11ComputeShader* cs = nullptr;
        ID3D11Buffer* cb = nullptr;
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_FLOAT;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        sv.Texture2DArray.MipLevels = 1;
        sv.Texture2DArray.ArraySize = 2;
        D3D11_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R32_FLOAT;
        uv.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
        uv.Texture2DArray.ArraySize = 2;
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 32;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        const bool ok = SUCCEEDED(dev->CreateTexture2D(&d, si, &st)) && SUCCEEDED(dev->CreateTexture2D(&md, nullptr, &mt)) &&
                        SUCCEEDED(dev->CreateTexture2D(&w, nullptr, &dt)) &&
                        SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &rb)) &&
                        SUCCEEDED(dev->CreateShaderResourceView(st, &sv, &srv)) &&
                        SUCCEEDED(dev->CreateUnorderedAccessView(mt, &uv, &uav)) &&
                        SUCCEEDED(dev->CreateComputeShader(kWindscreenDilateCS, sizeof(kWindscreenDilateCS), nullptr, &cs)) &&
                        SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &cb));
        if (!ok) {
            printf("  depth radius %d: setup failed\n", radius);
            ++failures;
        } else {
            struct {
                uint32_t origin[2], size[2], tex[2], slice;
                int32_t radius;
            } p{{kX0, kY0}, {kVW, kVH}, {kW, kH}, 1, radius};
            ctx->UpdateSubresource(cb, 0, nullptr, &p, 0, 0);
            ctx->CopyResource(mt, st);
            ctx->CSSetShader(cs, nullptr, 0);
            ctx->CSSetConstantBuffers(0, 1, &cb);
            ctx->CSSetShaderResources(0, 1, &srv);
            ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            ctx->Dispatch((kW + 7) / 8, (kH + 7) / 8, 1);
            ID3D11ShaderResourceView* noSrv = nullptr;
            ID3D11UnorderedAccessView* noUav = nullptr;
            ctx->CSSetShaderResources(0, 1, &noSrv);
            ctx->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
            ctx->CopyResource(dt, mt);
            ctx->CopyResource(rb, dt);
            int bad = 0, ring = 0;
            for (UINT sl = 0; sl < 2; ++sl) {
                D3D11_MAPPED_SUBRESOURCE m{};
                if (FAILED(ctx->Map(rb, sl, D3D11_MAP_READ, 0, &m))) {
                    printf("  depth radius %d: map failed\n", radius);
                    ++bad;
                    continue;
                }
                for (UINT y = 0; y < kH; ++y)
                    for (UINT x = 0; x < kW; ++x) {
                        const float got = ((const float*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch))[x];
                        float want = sl == 0 ? 0.2f : 0.7f;
                        if (sl == 1 && inVp(x, y)) {
                            bool inner = true;  // the square and every pixel within the radius in it
                            for (int dy = -radius; dy <= radius; ++dy)
                                for (int dx = -radius; dx <= radius; ++dx)
                                    inner = inner && isNear((int)x + dx, (int)y + dy);
                            want = inner ? 0.3f : 1.0f;
                            ring += (isNear((int)x, (int)y) && !inner) ? 1 : 0;
                        }
                        if (std::fabs(got - want) > 1e-6f) {
                            if (bad < 4)
                                printf("  depth radius %d: slice %u (%u, %u) %.3f, expected %.3f\n", radius, sl, x, y, got,
                                       want);
                            ++bad;
                        }
                    }
                ctx->Unmap(rb, sl);
            }
            printf("  depth radius %d: %d texels off, the square's outer ring made far %d (%s)\n", radius, bad, ring,
                   bad == 0 && ring > 0 ? "OK" : "WRONG");
            if (bad || ring == 0) ++failures;
        }
        Rel(cb);
        Rel(cs);
        Rel(uav);
        Rel(srv);
        Rel(rb);
        Rel(dt);
        Rel(mt);
        Rel(st);
    }
    UINT64 msgs = 0;
    if (info) {
        msgs = info->GetNumStoredMessages();
        for (UINT64 i = 0; i < msgs && i < 8; ++i) {
            SIZE_T len = 0;
            info->GetMessage(i, nullptr, &len);
            std::vector<char> buf(len);
            auto* msg = (D3D11_MESSAGE*)buf.data();
            if (SUCCEEDED(info->GetMessage(i, msg, &len))) printf("  debug layer: %s\n", msg->pDescription);
        }
    }
    printf("  debug layer: %s, %llu message(s)\n", debugLayer ? "on" : "not available", (unsigned long long)msgs);
    if (msgs) ++failures;
    Rel(info);
    Rel(ctx);
    Rel(dev);
    printf("Windscreen glass depth smoke: %s\n", failures ? "FAILED" : "OK");
    return failures ? 1 : 0;
}

// Called from --clones inside a group with its clones in: the scene's depth behind the engine's view `game` cleared to `value`,
// the sharpen, then a glass draw. True: the glass drew on a depth texture of the module that holds `value` everywhere, in the
// viewport and outside it.
bool GlassDepthIs(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11DepthStencilView* game, float value) {
    using namespace qvfr::windscreen;
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D11Resource> gameRes;
    ComPtr<ID3D11Texture2D> gameTex;
    game->GetResource(&gameRes);
    gameRes.As(&gameTex);
    D3D11_TEXTURE2D_DESC gd{};
    gameTex->GetDesc(&gd);
    const UINT w = gd.Width, h = gd.Height;
    CD3D11_TEXTURE2D_DESC td(DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, 1, D3D11_BIND_RENDER_TARGET);
    ComPtr<ID3D11Texture2D> color, key, stage;
    ComPtr<ID3D11RenderTargetView> rt;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &color)) || FAILED(dev->CreateTexture2D(&td, nullptr, &key)) ||
        FAILED(dev->CreateRenderTargetView(color.Get(), nullptr, &rt)))
        return false;
    td = CD3D11_TEXTURE2D_DESC(DXGI_FORMAT_R32_TYPELESS, w, h, 1, 1, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &stage))) return false;
    // Stand-in shaders: only their addresses count.
    auto* sharp = reinterpret_cast<ID3D11PixelShader*>(color.Get());
    auto* glass = reinterpret_cast<ID3D11PixelShader*>(key.Get());
    constexpr char a[] = "sharp_strength", b[] = "VehicleWindscreen rainControlMap_tex", none[] = "-";
    OnPixelShaderMade(sharp, a, sizeof(a));
    OnPixelShaderMade(glass, b, sizeof(b));
    SetDepth(1);
    BeginGroup(false);
    const D3D11_VIEWPORT vp{float(kX0), float(kY0), float(w - 8), float(h - 8), 0, 1};
    ctx->ClearDepthStencilView(game, D3D11_CLEAR_DEPTH, value, 0);
    ID3D11RenderTargetView* bound[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {rt.Get()};
    ID3D11DepthStencilView* depth = game;
    if (!qvfr::clones::MapTargets(ctx, 1, rt.GetAddressOf(), game, bound, &depth, nullptr)) depth = game, bound[0] = rt.Get();  // as quad's hook
    ctx->OMSetRenderTargets(1, bound, depth);
    ctx->RSSetViewports(1, &vp);
    ComPtr<ID3D11DepthStencilView> scene, drawn;
    ctx->OMGetRenderTargets(0, nullptr, &scene);
    struct Args {
        ID3D11DeviceContext* ctx;
        ComPtr<ID3D11DepthStencilView>* out;
    } args{ctx, &drawn};
    const auto note = [](void* p) {
        Args& x = *static_cast<Args*>(p);
        x.ctx->OMGetRenderTargets(0, nullptr, x.out->ReleaseAndGetAddressOf());
    };
    OnPixelShaderSet(sharp);
    bool ok = !OnDraw(ctx, note, &args);
    OnPixelShaderSet(glass);
    ok = OnDraw(ctx, note, &args) && drawn && drawn != scene && ok;
    if (ok) {
        ComPtr<ID3D11Resource> res;
        ComPtr<ID3D11Texture2D> tex;
        drawn->GetResource(&res);
        res.As(&tex);
        D3D11_DEPTH_STENCIL_VIEW_DESC vd{};
        drawn->GetDesc(&vd);
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        const UINT slice = vd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY ? vd.Texture2DArray.FirstArraySlice : 0;
        ctx->CopySubresourceRegion(stage.Get(), 0, 0, 0, 0, tex.Get(), D3D11CalcSubresource(0, slice, d.MipLevels), nullptr);
        D3D11_MAPPED_SUBRESOURCE m{};
        ok = SUCCEEDED(ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m));
        if (ok) {
            float lo = 9, hi = -9;
            for (UINT y = 0; y < h; ++y)
                for (UINT x = 0; x < w; ++x) {
                    const float v = reinterpret_cast<const float*>(static_cast<const BYTE*>(m.pData) + (size_t)y * m.RowPitch)[x];
                    lo = std::fmin(lo, v), hi = std::fmax(hi, v);
                }
            ctx->Unmap(stage.Get(), 0);
            ok = std::fabs(lo - value) < 1e-6f && std::fabs(hi - value) < 1e-6f;
            if (!ok) printf("  the glass's depth is %.3f to %.3f, the scene's %.3f\n", lo, hi, value);
        }
    }
    EndGroup();
    OnPixelShaderSet(nullptr);
    SetDepth(-1);
    OnPixelShaderMade(sharp, none, sizeof(none));
    OnPixelShaderMade(glass, none, sizeof(none));
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    return ok;
}

// Called from --clones in and outside the SR post pass, with radius 1 and 0: the scene's depth cleared to zero after
// the sharpen, then the depth bound for the glass draw read back. In SR the glass tests the copy made at the sharpen
// (also with radius 0); with another depth texture at the glass, or outside SR, the depth as it is then.
bool CheckGlassDepth(ID3D11Device* dev, ID3D11DeviceContext* ctx, bool srPost) {
    using namespace qvfr::windscreen;
    using Microsoft::WRL::ComPtr;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kW;
    td.Height = kH;
    td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> color, depth, stage;
    ComPtr<ID3D11RenderTargetView> rt;
    ComPtr<ID3D11DepthStencilView> ds, other;
    ComPtr<ID3D11Texture2D> second;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &color)) ||
        FAILED(dev->CreateRenderTargetView(color.Get(), nullptr, &rt))) return false;
    td.Format = DXGI_FORMAT_D32_FLOAT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &depth)) ||
        FAILED(dev->CreateDepthStencilView(depth.Get(), nullptr, &ds))) return false;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &second)) ||
        FAILED(dev->CreateDepthStencilView(second.Get(), nullptr, &other))) return false;
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &stage))) return false;
    D3D11_VIEWPORT vp{float(kX0), float(kY0), float(kVW), float(kVH), 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->OMSetRenderTargets(1, rt.GetAddressOf(), ds.Get());
    auto* sharp = reinterpret_cast<ID3D11PixelShader*>(color.Get());
    auto* glass = reinterpret_cast<ID3D11PixelShader*>(depth.Get());
    constexpr char a[] = "sharp_strength", b[] = "VehicleWindscreen rainControlMap_tex";
    OnPixelShaderMade(sharp, a, sizeof(a));
    OnPixelShaderMade(glass, b, sizeof(b));
    struct Sample { ID3D11DeviceContext* ctx; ID3D11Texture2D* stage; bool copied; };
    auto capture = [](void* arg) {
        auto& sample = *static_cast<Sample*>(arg);
        ComPtr<ID3D11DepthStencilView> bound;
        sample.ctx->OMGetRenderTargets(0, nullptr, &bound);
        if (!bound) return;
        ComPtr<ID3D11Resource> res;
        bound->GetResource(&res);
        sample.ctx->CopyResource(sample.stage, res.Get());
        sample.copied = true;
    };
    bool ok = true;
    for (int radius = 1; radius >= 0; --radius) {
        SetDepth(radius);
        for (int i = 0; i < 2; ++i) {
            BeginGroup(false);
            ctx->OMSetRenderTargets(1, rt.GetAddressOf(), ds.Get());
            ctx->ClearDepthStencilView(ds.Get(), D3D11_CLEAR_DEPTH, 1, 0);
            OnPixelShaderSet(sharp);
            Sample sample{ctx, stage.Get(), false};
            if (OnDraw(ctx, capture, &sample)) ok = false;
            ctx->ClearDepthStencilView(ds.Get(), D3D11_CLEAR_DEPTH, 0, 0);
            if (i) {
                ctx->ClearDepthStencilView(other.Get(), D3D11_CLEAR_DEPTH, 0.5f, 0);
                ctx->OMSetRenderTargets(1, rt.GetAddressOf(), other.Get());
            }
            OnPixelShaderSet(glass);
            // Not handled: the detour draws with the game's depth bound.
            const bool handled = OnDraw(ctx, capture, &sample);
            if (!handled) capture(&sample);
            if (handled != (radius > 0 || srPost) || !sample.copied) ok = false;
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                const float expected = i ? 0.5f : srPost ? 1.f : 0.f;
                const auto* row = reinterpret_cast<const float*>(static_cast<BYTE*>(m.pData) + kY0 * m.RowPitch);
                if (row[kX0] != expected) ok = false;
                ctx->Unmap(stage.Get(), 0);
            } else ok = false;
            EndGroup();
        }
    }
    OnPixelShaderSet(nullptr);
    SetDepth(-1);
    // The stand-in shaders off the module's lists (its sharpen slots are few).
    constexpr char none[] = "-";
    OnPixelShaderMade(sharp, none, sizeof(none));
    OnPixelShaderMade(glass, none, sizeof(none));
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    Shutdown();
    return ok;
}
