// --mvr-vs: the proxy's MVR vertex shader module (mvr_vs.h) on a real D3D11 device, without SteamVR and without the
// proxy DLL (NVIDIA with Multi-View Rendering only; elsewhere the test reports a skip). With --instancing the patch
// that draws the views by instancing, see the end.
// - A vertex shader created with the module off (original) and on (patched through the hook and NVAPI).
// - Both draw the same rectangle into slice 0 of a 2-slice target with Multi-View Rendering off (as in the game at
//   gate B6): pixels must be equal and slice 1 untouched.
// - With Multi-View Rendering on (2 views, slices 0 and 1) and the module's constant buffer in slot 3 (view 1: M = a
//   shift by 0.25 in x, clip planes keep x >= 0 of view 0), slice 1 must hold the shifted right half of the rectangle.
// - A vertex shader that already has a clip distance output is refused and created as the original.
// - B20 K1, view 0's gated transform: with slot 3 unbound, and with a buffer of other data in it (as the game's own
//   buffers left there), the patched shader draws exactly as the original; with view 0's rows and the key (M_0 = the
//   top-left quarter, C_0 keeps x <= 0 of view 0) it draws like an HLSL shader that does the same directly (colors
//   within 1/255, the same coverage).
// With --instancing the module makes another patch, which takes its view from the instance number, so these differ:
// - The two views are one draw with two instances, the key row and a viewport for each view. View 1's viewport is the
//   right half moved by the same shift and M scales that half to it, so slice 1 must hold the same picture as above.
// - Refused is a vertex shader that writes an array slice of its own (clip distances are no obstacle).
// - View 0 has no transform. Without the key (slot 3 unbound, other data in it) two instances draw as the original into
//   slice 0 and leave slice 1 alone.
// Checks the module's counters and the debug layer.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <nvapi.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "mvr_patch.h"
#include "mvr_vs.h"
#include "smoke_device.h"

using Microsoft::WRL::ComPtr;

namespace {

const char kHlsl[] = R"(
struct VsOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VsOut VS(uint id : SV_VertexID) {
    float2 uv = float2(id & 1, id >> 1);
    VsOut o;
    o.pos = float4(lerp(-0.6, 0.6, uv.x), lerp(0.5, -0.5, uv.y), 0.5, 1);
    o.uv = uv;
    return o;
}
// What the patch refuses: clip distances of its own, by instancing an array slice of its own.
#ifdef INSTANCING
#define OWN uint own : SV_RenderTargetArrayIndex
#define OWN_VALUE 0
#else
#define OWN float4 own : SV_ClipDistance0
#define OWN_VALUE float4(1, 1, 1, 1)
#endif
struct RefusedOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; OWN; };
RefusedOut VSRefused(uint id : SV_VertexID) {
    VsOut v = VS(id);
    RefusedOut o;
    o.pos = v.pos;
    o.uv = v.uv;
    o.own = OWN_VALUE;
    return o;
}
struct ClipOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 clip : SV_ClipDistance0; };
ClipOut VSCorner(uint id : SV_VertexID) {
    VsOut v = VS(id);
    ClipOut o;
    o.pos = float4(0.5 * v.pos.x - 0.5 * v.pos.w, 0.5 * v.pos.y + 0.5 * v.pos.w, v.pos.z, v.pos.w);
    o.uv = v.uv;
    o.clip = float4(-v.pos.x, v.pos.w, v.pos.w, v.pos.w);
    return o;
}
float4 PS(VsOut i) : SV_Target { return float4(i.uv, 0.5, 1); }
)";

constexpr UINT kW = 64, kH = 48;
constexpr float kShift = 0.25f;  // view 1: x + 0.25 * w in clip space

ComPtr<ID3DBlob> Compile(const char* entry, const char* target) {
    ComPtr<ID3DBlob> code, err;
    const D3D_SHADER_MACRO inst[] = {{"INSTANCING", "1"}, {}};
    if (FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, "mvr_vs_smoke", g_smokeInstancing ? inst : nullptr, nullptr, entry,
                          target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err))) {
        printf("D3DCompile %s: %s\n", entry, err ? (const char*)err->GetBufferPointer() : "?");
        return nullptr;
    }
    return code;
}

struct Target {
    ComPtr<ID3D11Texture2D> tex, staging;
    ComPtr<ID3D11RenderTargetView> rtv;  // both slices
};

bool MakeTarget(ID3D11Device* dev, Target& t) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = kW;
    d.Height = kH;
    d.MipLevels = 1;
    d.ArraySize = 2;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc = {1, 0};
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &t.tex))) return false;
    d.BindFlags = 0;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &t.staging))) return false;
    D3D11_RENDER_TARGET_VIEW_DESC r{};
    r.Format = d.Format;
    r.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
    r.Texture2DArray.ArraySize = 2;
    return SUCCEEDED(dev->CreateRenderTargetView(t.tex.Get(), &r, &t.rtv));
}

// `twice`: two instances and a viewport for each view, as the pass module draws by instancing.
void Draw(ID3D11DeviceContext* ctx, Target& t, ID3D11VertexShader* vs, ID3D11PixelShader* ps, bool twice = false) {
    const float clear[4] = {0, 0, 0, 0};
    ctx->ClearRenderTargetView(t.rtv.Get(), clear);
    ctx->OMSetRenderTargets(1, t.rtv.GetAddressOf(), nullptr);
    // View 1's: the right half of the target, moved by the shift (it ends outside the target).
    const D3D11_VIEWPORT vps[2] = {{0, 0, (float)kW, (float)kH, 0, 1},
                                   {(0.5f + 0.5f * kShift) * kW, 0, 0.5f * kW, (float)kH, 0, 1}};
    ctx->RSSetViewports(twice ? 2 : 1, vps);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->IASetInputLayout(nullptr);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    if (twice)
        ctx->DrawInstanced(4, 2, 0, 0);
    else
        ctx->Draw(4, 0);
}

// Both slices as RGBA8, slice after slice.
std::vector<uint32_t> Read(ID3D11DeviceContext* ctx, Target& t) {
    ctx->CopyResource(t.staging.Get(), t.tex.Get());
    std::vector<uint32_t> px(2 * kW * kH);
    for (UINT s = 0; s < 2; ++s) {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(t.staging.Get(), s, D3D11_MAP_READ, 0, &m))) return {};
        for (UINT y = 0; y < kH; ++y)
            memcpy(&px[(s * kH + y) * kW], (const uint8_t*)m.pData + y * m.RowPitch, kW * 4);
        ctx->Unmap(t.staging.Get(), s);
    }
    return px;
}

bool SetViews(ID3D11DeviceContext* ctx, NvU32 views) {
    NV_MULTIVIEW_PARAMS p = {};
    p.version = NV_MULTIVIEW_PARAMS_VER;
    p.numViews = views;
    for (NvU32 i = 0; i < 4; ++i) p.renderTargetIndexOffset[i] = i;
    return NvAPI_D3D_SetMultiViewMode(ctx, &p) == NVAPI_OK;
}

}  // namespace

int RunMvrVs() {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    bool debugLayer = false;
    if (!OpenSmokeDevice(dev, ctx, debugLayer)) return 1;
    const bool instanced = g_smokeInstancing;
    ComPtr<ID3D11InfoQueue> info;
    if (debugLayer) dev.As(&info);
    if (!qvfr::mvrvs::TestInstall(dev.Get())) {
        printf("MVR VS: the hook could not be installed: SKIPPED\n");
        return 0;
    }
    if (qvfr::mvrvs::DeviceApi(dev.Get()) != SmokeApi()) {
        printf("MVR VS: %s\n", instanced ? "FAIL (the graphics card did not get the instanced patch)"
                                         : "no NVIDIA Multi-View Rendering on this GPU: SKIPPED");
        return instanced ? 1 : 0;
    }

    ComPtr<ID3DBlob> vsCode = Compile("VS", "vs_5_0"), refusedCode = Compile("VSRefused", "vs_5_0"),
                     cornerCode = Compile("VSCorner", "vs_5_0"), psCode = Compile("PS", "ps_5_0");
    if (!vsCode || !refusedCode || !cornerCode || !psCode) return 1;
    ComPtr<ID3D11VertexShader> vsOrig, vsPatched, vsRefused, vsCorner;
    ComPtr<ID3D11PixelShader> ps;
    qvfr::mvrvs::TestSetEnabled(false);
    bool made = SUCCEEDED(dev->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vsOrig));
    made = made && SUCCEEDED(dev->CreateVertexShader(cornerCode->GetBufferPointer(), cornerCode->GetBufferSize(),
                                                     nullptr, &vsCorner));
    const qvfr::mvrvs::TestState off = qvfr::mvrvs::TestGet();
    qvfr::mvrvs::TestSetEnabled(true);
    made = made &&
           SUCCEEDED(dev->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vsPatched));
    const qvfr::mvrvs::TestState afterPatch = qvfr::mvrvs::TestGet();
    made = made &&
           SUCCEEDED(dev->CreateVertexShader(refusedCode->GetBufferPointer(), refusedCode->GetBufferSize(), nullptr,
                                             &vsRefused));
    const qvfr::mvrvs::TestState afterRefused = qvfr::mvrvs::TestGet();
    made = made && SUCCEEDED(dev->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps));
    Target t;
    made = made && MakeTarget(dev.Get(), t);
    // Constant buffer of the patch (mvr_vs.h): view 1 = M_1 (4 rows), then its 4 clip planes in view 0's clip space;
    // view 0's rows (8..16) zero: view 0 as before.
    float rows[qvfr::mvrvs::kCbRows][4] = {
        {1, 0, 0, kShift}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1},  // M_1
        {1, 0, 0, 0},      {0, 0, 0, 1}, {0, 0, 0, 1}, {0, 0, 0, 1},  // x >= 0 (w > 0 for the rest)
    };
    if (instanced) {  // M_1 = view 0's right half to the whole of view 1, then the key row: the magic, view 1's slice
        const float m1x[4] = {2, 0, 0, -1};
        const uint32_t key[4] = {qvfr::dxbc::kMvrVsMagic, 1};
        memcpy(rows[0], m1x, sizeof(m1x));
        memset(rows[4], 0, 4 * sizeof(rows[0]));
        memcpy(rows[qvfr::mvrvs::kCbInstKeyRow], key, sizeof(key));
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(rows);
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    D3D11_SUBRESOURCE_DATA init{rows, 0, 0};
    ComPtr<ID3D11Buffer> cb, cornerCb, otherCb;
    made = made && SUCCEEDED(dev->CreateBuffer(&bd, &init, &cb));
    // View 0 in the top-left quarter (x_c = x/2 - w/2, y_c = y/2 + w/2), x <= 0 of view 0 kept, the key set.
    float view0[9][4] = {{0.5f, 0, 0, -0.5f}, {0, 0.5f, 0, 0.5f}, {0, 0, 1, 0}, {0, 0, 0, 1},  // M_0
                         {-1, 0, 0, 0},       {0, 0, 0, 1},       {0, 0, 0, 1}, {0, 0, 0, 1},  // C_0
                         {}};                                                                  // key
    memcpy(&view0[8][0], &qvfr::dxbc::kMvrVsMagic, sizeof(uint32_t));
    memcpy(rows[qvfr::mvrvs::kCbView0Row], view0, sizeof(view0));
    made = made && SUCCEEDED(dev->CreateBuffer(&bd, &init, &cornerCb));
    // A buffer of other data (a game's buffer left in slot 3): the views' rows set, the key not.
    view0[8][0] = 0.37f;
    memcpy(rows[qvfr::mvrvs::kCbView0Row], view0, sizeof(view0));
    if (instanced) rows[qvfr::mvrvs::kCbInstKeyRow][0] = 0.37f;
    made = made && SUCCEEDED(dev->CreateBuffer(&bd, &init, &otherCb));
    if (!made) {
        printf("MVR VS: D3D11 objects could not be created\n");
        return 1;
    }
    ctx->VSSetConstantBuffers(qvfr::mvrvs::kCbSlot, 1, cb.GetAddressOf());

    // Multi-View Rendering off: the original and the patched shader draw the same pixels into slice 0.
    Draw(ctx.Get(), t, vsOrig.Get(), ps.Get());
    const std::vector<uint32_t> ref = Read(ctx.Get(), t);
    Draw(ctx.Get(), t, vsPatched.Get(), ps.Get());
    const std::vector<uint32_t> pat = Read(ctx.Get(), t);
    // The refused shader (original) draws like the first one.
    Draw(ctx.Get(), t, vsRefused.Get(), ps.Get());
    const std::vector<uint32_t> refusedImg = Read(ctx.Get(), t);
    // Multi-View Rendering on (test only; the game stays at one view in gate B6).
    const bool mvrSet = instanced || SetViews(ctx.Get(), 2);
    Draw(ctx.Get(), t, vsPatched.Get(), ps.Get(), instanced);
    const bool mvrOff = instanced || SetViews(ctx.Get(), 1);
    const std::vector<uint32_t> mvr = Read(ctx.Get(), t);
    // B20 K1: slot 3 unbound (as in the game outside the MVR pass; the debug layer's note about it is muted here).
    if (info) {
        D3D11_MESSAGE_ID deny[] = {D3D11_MESSAGE_ID_DEVICE_DRAW_CONSTANT_BUFFER_NOT_SET};
        D3D11_INFO_QUEUE_FILTER f{};
        f.DenyList.NumIDs = 1;
        f.DenyList.pIDList = deny;
        info->PushStorageFilter(&f);
    }
    ID3D11Buffer* none = nullptr;
    ctx->VSSetConstantBuffers(qvfr::mvrvs::kCbSlot, 1, &none);
    Draw(ctx.Get(), t, vsPatched.Get(), ps.Get(), instanced);
    const std::vector<uint32_t> unbound = Read(ctx.Get(), t);
    if (info) info->PopStorageFilter();
    ctx->VSSetConstantBuffers(qvfr::mvrvs::kCbSlot, 1, otherCb.GetAddressOf());
    Draw(ctx.Get(), t, vsPatched.Get(), ps.Get(), instanced);
    const std::vector<uint32_t> other = Read(ctx.Get(), t);
    // View 0 in the corner: the patched shader with view 0's rows, the HLSL reference (not checked by instancing).
    ctx->VSSetConstantBuffers(qvfr::mvrvs::kCbSlot, 1, cornerCb.GetAddressOf());
    Draw(ctx.Get(), t, vsPatched.Get(), ps.Get());
    const std::vector<uint32_t> corner = Read(ctx.Get(), t);
    Draw(ctx.Get(), t, vsCorner.Get(), ps.Get());
    const std::vector<uint32_t> cornerRef = Read(ctx.Get(), t);
    if (ref.empty() || pat.empty() || refusedImg.empty() || mvr.empty() || unbound.empty() || other.empty() ||
        corner.empty() || cornerRef.empty()) {
        printf("MVR VS: read-back failed\n");
        return 1;
    }

    int covered = 0, diffOff = 0, slice1Off = 0, diffRefused = 0, diffMvr0 = 0, diffMvr1 = 0, rightHalf = 0;
    const int shiftPx = (int)(kShift * 0.5f * kW + 0.5f);
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 0; x < kW; ++x) {
            const size_t i0 = y * kW + x, i1 = (kH + y) * kW + x;
            covered += ref[i0] != 0;
            diffOff += pat[i0] != ref[i0];
            slice1Off += pat[i1] != 0;
            diffRefused += refusedImg[i0] != ref[i0];
            diffMvr0 += mvr[i0] != ref[i0];
            // Slice 1: view 0's pixel shifted right, only where view 0's x >= 0 (the right half of the target).
            const int sx = (int)x - shiftPx;
            uint32_t expect = 0;
            if (sx >= (int)kW / 2 && sx < (int)kW) expect = ref[y * kW + sx];
            rightHalf += expect != 0;
            diffMvr1 += mvr[i1] != expect;
        }
    int diffUnbound = 0, diffOther = 0, cornerCovered = 0, cornerCoverage = 0, cornerColor = 0, cornerOutside = 0;
    for (size_t i = 0; i < unbound.size(); ++i) {
        diffUnbound += unbound[i] != ref[i];
        diffOther += other[i] != ref[i];
    }
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 0; x < kW; ++x) {
            const size_t i = y * kW + x;
            const uint32_t a = corner[i], b = cornerRef[i];
            cornerCovered += b != 0;
            cornerOutside += a != 0 && (x >= kW / 4 || y >= kH / 2);  // x <= 0 of view 0 lands left of kW / 4
            if ((a != 0) != (b != 0)) {
                ++cornerCoverage;
                continue;
            }
            for (int c = 0; c < 32; c += 8)
                if (abs((int)((a >> c) & 0xFF) - (int)((b >> c) & 0xFF)) > 1) {
                    ++cornerColor;
                    break;
                }
        }
    const qvfr::mvrvs::TestState s = qvfr::mvrvs::TestGet();

    int warnings = 0;
    if (info) {
        for (UINT64 i = 0, n = info->GetNumStoredMessages(); i < n; ++i) {
            SIZE_T size = 0;
            info->GetMessage(i, nullptr, &size);
            std::vector<char> buf(size);
            auto* msg = (D3D11_MESSAGE*)buf.data();
            if (FAILED(info->GetMessage(i, msg, &size)) || msg->Severity > D3D11_MESSAGE_SEVERITY_WARNING) continue;
            ++warnings;
            printf("D3D11 debug layer: %.*s\n", (int)msg->DescriptionByteLength, msg->pDescription);
        }
    }

    const bool countsOk = off.made == 0 && afterPatch.made == 1 && afterPatch.patched == 1 && afterRefused.made == 2 &&
                          afterRefused.refused == 1 && afterRefused.patched == 1 && s.nvapiFailed == 0 && s.faults == 0;
    const bool imageOk = covered > 0 && diffOff == 0 && slice1Off == 0 && diffRefused == 0;
    const bool mvrOk = mvrSet && mvrOff && rightHalf > 0 && diffMvr0 == 0 && diffMvr1 == 0;
    const bool noKeyOk = diffUnbound == 0 && diffOther == 0;
    const bool view0Ok = noKeyOk && (instanced || (cornerCovered > 0 && cornerCoverage == 0 && cornerColor == 0 &&
                                                   cornerOutside == 0));
    const bool ok = countsOk && imageOk && mvrOk && view0Ok && !warnings;
    printf("MVR VS: %s; the views by %s; counters: made %llu, patched %llu, refused %llu, creation failures %llu, "
           "skipped %llu, faults %llu",
           ok ? "PASS" : "FAIL", instanced ? "instancing" : "Multi-View Rendering", s.made, s.patched, s.refused,
           s.nvapiFailed, s.skipped, s.faults);
    if (!instanced) printf(", largest output register o%u", s.maxOutputReg);
    printf(" (%s)\n", countsOk ? "OK" : "WRONG");
    printf("  One view: rectangle %d px, patched vs original %d px differ, slice 1 written %d px, refused shader %d px "
           "differ (%s)\n",
           covered, diffOff, slice1Off, diffRefused, imageOk ? "OK" : "WRONG");
    printf("  Two views (test only): set %s, view 0 %d px differ, view 1 (shifted right half, %d px) %d px differ "
           "(%s)\n",
           mvrSet && mvrOff ? "ok" : "FAILED", diffMvr0, rightHalf, diffMvr1, mvrOk ? "OK" : "WRONG");
    if (instanced)
        printf("  two instances without the key: vs the original, slot 3 unbound %d px and other data in slot 3 %d px "
               "differ (%s)\n",
               diffUnbound, diffOther, view0Ok ? "OK" : "WRONG");
    else
        printf("  view 0's transform (B20 K1): vs the original, slot 3 unbound %d px and other data in slot 3 %d px "
               "differ; view 0 in the corner %d px, vs HLSL reference %d px coverage and %d px color differ, %d px outside the "
               "corner (%s)\n",
               diffUnbound, diffOther, cornerCovered, cornerCoverage, cornerColor, cornerOutside,
               view0Ok ? "OK" : "WRONG");
    printf("  debug layer %s, %d warnings\n", debugLayer ? "on" : "not installed", warnings);
    return ok ? 0 : 1;
}
