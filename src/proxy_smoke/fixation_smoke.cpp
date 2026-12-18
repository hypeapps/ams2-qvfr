// --fixation-depth: the scene depth for an entry's convergence (fixation_depth.h, shaders/fixation_depth.hlsl) on a WARP
// device, without SteamVR and without the proxy DLL. A two-slice R32 linear depth (distance / far) with a view at
// (8, 4) of 48 x 40 in slice 1. Checks:
// - each of the 5 x 5 outputs is near / (linear x far) of the texel it reads (centre + offset x half step), clamped to
//   the view, and 0 for the sky (>= 0.99999) and for 0;
// - slice 0 and texels outside the view are never read;
// - the compute state bound before the pass is bound after it;
// - a multisampled or non-R32 depth, a view outside the texture and a missing far plane are refused with a reason.
#include <windows.h>
#include <d3d11.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "fixation_depth.h"

namespace {

constexpr UINT kW = 64, kH = 48, kX0 = 8, kY0 = 4, kVW = 48, kVH = 40;
constexpr float kFar = 1000.0f;

template <class T>
void Rel(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

// The linear depth of texel (x, y) in slice 1: distinct per texel, the sky in one column, 0 in one row.
float Linear(int x, int y) {
    if (x == 40) return 1.0f;
    if (y == 30) return 0.0f;
    return 0.0005f * (1 + x) + 0.01f * (1 + y);
}

}  // namespace

int RunFixationDepth() {
    printf("Convergence depth smoke (fixation_depth, %ux%u, view %u,%u %ux%u in slice 1)\n", kW, kH, kX0, kY0, kVW, kVH);
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr,
                                 &ctx))) {
        printf("D3D11CreateDevice (WARP) failed\n");
        return 1;
    }
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
        if (!ok) ++failures;
    };

    std::vector<float> src((size_t)kW * kH * 2, 0.5f);  // slice 0: 0.5 everywhere (never read)
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 0; x < kW; ++x) {
            const bool inView = x >= kX0 && x < kX0 + kVW && y >= kY0 && y < kY0 + kVH;
            src[(size_t)kW * kH + (size_t)y * kW + x] = inView ? Linear((int)x, (int)y) : 0.25f;
        }
    D3D11_TEXTURE2D_DESC d{};
    d.Width = kW;
    d.Height = kH;
    d.MipLevels = 1;
    d.ArraySize = 2;
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    D3D11_SUBRESOURCE_DATA si[2] = {{src.data(), kW * 4, 0}, {src.data() + (size_t)kW * kH, kW * 4, 0}};
    ID3D11Texture2D* lin = nullptr;
    if (FAILED(dev->CreateTexture2D(&d, si, &lin))) {
        printf("linear depth texture not made\n");
        return 1;
    }

    // Compute state of "the game", to be found again after the pass.
    D3D11_TEXTURE2D_DESC gd{};
    gd.Width = gd.Height = 4;
    gd.MipLevels = gd.ArraySize = 1;
    gd.Format = DXGI_FORMAT_R32_FLOAT;
    gd.SampleDesc.Count = 1;
    gd.Usage = D3D11_USAGE_DEFAULT;
    gd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    ID3D11Texture2D* gt = nullptr;
    ID3D11ShaderResourceView* gSrv = nullptr;
    ID3D11UnorderedAccessView* gUav = nullptr;
    ID3D11Buffer* gCb = nullptr;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    dev->CreateTexture2D(&gd, nullptr, &gt);
    gd.Format = DXGI_FORMAT_R32_FLOAT;
    if (gt) dev->CreateShaderResourceView(gt, nullptr, &gSrv);
    ID3D11Texture2D* gt2 = nullptr;
    dev->CreateTexture2D(&gd, nullptr, &gt2);
    if (gt2) dev->CreateUnorderedAccessView(gt2, nullptr, &gUav);
    dev->CreateBuffer(&bd, nullptr, &gCb);
    ctx->CSSetShaderResources(0, 1, &gSrv);
    ctx->CSSetUnorderedAccessViews(0, 1, &gUav, nullptr);
    ctx->CSSetConstantBuffers(0, 1, &gCb);

    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = sd.Height = qvfr::fixdepth::kSize;
    sd.MipLevels = sd.ArraySize = 1;
    sd.Format = DXGI_FORMAT_R32_TYPELESS;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* rb = nullptr;
    dev->CreateTexture2D(&sd, nullptr, &rb);

    struct Case {
        int px, py, halfStep;
        const char* what;
    };
    const Case cases[] = {{30, 20, 3, "the view's middle"},
                          {kX0 + 1, kY0 + 1, 4, "near the view's top-left corner (clamped)"},
                          {38, 28, 2, "a sky column and a row of 0 in the grid"},
                          {kX0 + kVW + 5, kY0 + kVH + 5, 1, "a centre beyond the view (clamped)"}};
    for (const Case& k : cases) {
        qvfr::fixdepth::Request r;
        r.linear = lin;
        r.slice = 1;
        r.viewX = kX0;
        r.viewY = kY0;
        r.viewW = kVW;
        r.viewH = kVH;
        r.px = k.px;
        r.py = k.py;
        r.halfStep = k.halfStep;
        r.farM = kFar;
        const char* why = nullptr;
        ID3D11Texture2D* out = qvfr::fixdepth::Make(ctx, r, &why);
        char line[160];
        snprintf(line, sizeof line, "%s: made%s%s", k.what, why ? " - " : "", why ? why : "");
        check(out != nullptr, line);
        if (!out || !rb) continue;
        ctx->CopyResource(rb, out);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(rb, 0, D3D11_MAP_READ, 0, &m))) {
            check(false, "read back");
            continue;
        }
        int bad = 0;
        float worst = 0;
        auto clampi = [](int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; };
        const int cx = clampi(k.px, kX0, kX0 + kVW - 1), cy = clampi(k.py, kY0, kY0 + kVH - 1);
        for (int j = 0; j < qvfr::fixdepth::kSize; ++j)
            for (int i = 0; i < qvfr::fixdepth::kSize; ++i) {
                const int x = clampi(cx + (i - 2) * k.halfStep, kX0, kX0 + kVW - 1);
                const int y = clampi(cy + (j - 2) * k.halfStep, kY0, kY0 + kVH - 1);
                const float l = Linear(x, y);
                const float want = l > 0 && l < 0.99999f ? qvfr::fixdepth::kNearM / (l * kFar) : 0.0f;
                const float got = ((const float*)((const uint8_t*)m.pData + (size_t)j * m.RowPitch))[i];
                const float err = std::fabs(got - want) / (want > 0 ? want : 1.0f);
                if (err > worst) worst = err;
                if (err > 1e-5f) ++bad;
            }
        ctx->Unmap(rb, 0);
        snprintf(line, sizeof line, "%s: 25 outputs near / (linear x far), %d off (worst relative error %.2g)", k.what,
                 bad, worst);
        check(bad == 0, line);
    }

    ID3D11ShaderResourceView* aSrv = nullptr;
    ID3D11UnorderedAccessView* aUav = nullptr;
    ID3D11Buffer* aCb = nullptr;
    ctx->CSGetShaderResources(0, 1, &aSrv);
    ctx->CSGetUnorderedAccessViews(0, 1, &aUav);
    ctx->CSGetConstantBuffers(0, 1, &aCb);
    check(aSrv == gSrv && aUav == gUav && aCb == gCb, "the compute state bound before is bound after");
    Rel(aSrv);
    Rel(aUav);
    Rel(aCb);

    // Refusals.
    {
        qvfr::fixdepth::Request r;
        r.linear = lin;
        r.slice = 1;
        r.viewX = kX0;
        r.viewY = kY0;
        r.viewW = kVW;
        r.viewH = kVH;
        r.px = 30;
        r.py = 20;
        r.farM = 0;
        const char* why = nullptr;
        check(!qvfr::fixdepth::Make(ctx, r, &why) && why, "no far plane: refused");
        r.farM = kFar;
        r.viewW = kW;
        check(!qvfr::fixdepth::Make(ctx, r, &why) && why, "a view outside the texture: refused");
        r.viewW = kVW;
        r.slice = 2;
        check(!qvfr::fixdepth::Make(ctx, r, &why) && why, "a slice the texture has not: refused");
        D3D11_TEXTURE2D_DESC bad = d;
        bad.ArraySize = 1;
        bad.Format = DXGI_FORMAT_R16_TYPELESS;
        ID3D11Texture2D* t16 = nullptr;
        dev->CreateTexture2D(&bad, nullptr, &t16);
        r.linear = t16;
        r.slice = 0;
        check(t16 && !qvfr::fixdepth::Make(ctx, r, &why) && why, "an R16 depth: refused");
        Rel(t16);
        bad = d;
        bad.ArraySize = 1;
        bad.SampleDesc.Count = 4;
        ID3D11Texture2D* tms = nullptr;
        dev->CreateTexture2D(&bad, nullptr, &tms);
        r.linear = tms;
        if (tms) check(!qvfr::fixdepth::Make(ctx, r, &why) && why, "a multisampled depth: refused");
        Rel(tms);
    }

    qvfr::fixdepth::Release();
    Rel(rb);
    Rel(gCb);
    Rel(gUav);
    Rel(gt2);
    Rel(gSrv);
    Rel(gt);
    Rel(lin);
    ctx->ClearState();
    Rel(ctx);
    Rel(dev);
    printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
