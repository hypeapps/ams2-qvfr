// --cockpit-lights: verifies qvfr::lights cockpit headlight-bleed DXBC patching on a real D3D11 device:
// - compiles an unshadowed deferred-light PS (lightViewPos + lightColour + cb12 viewI + div by v2.w + o0/o1),
// - verifies twin PS creation, BeforeDraw swap, and AfterDraw restore,
// - renders 3 physical cases (cockpit 1.0 m car headlight -> faded to 0; outside 3.0 m -> 100%; cockpit 1.0 m
//   overhead track lamp with 45 deg pitched viewI -> 100%),
// - verifies shadowed light PS (cShadowMatrix) is ignored,
// - verifies cross-thread BeforeDraw is ignored while render thread is in Phase2,
// - verifies disabled config leaves Active() false.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

#include "common.h"
#include "lights.h"

namespace {

using Microsoft::WRL::ComPtr;

const char* kVsSrc = R"(
struct VSOut {
    float4 pos : SV_Position;
    float4 v1  : TEXCOORD0;
    float4 v2  : TEXCOORD1;
};
cbuffer VsCb : register(b0) { float4 v2Val; };
VSOut main(uint id : SV_VertexID) {
    VSOut o;
    float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);
    o.pos = float4(p, 0.0, 1.0);
    o.v1 = float4(0, 0, 0, 0);
    o.v2 = v2Val;
    return o;
}
)";

// Mirrors AMS2's unshadowed deferred-light PS structure:
// - cb0 contains lightViewPos and lightColour
// - cb12 (COMMON_BUFFER2) declares row_major viewI at cb12[4..7]
// - computes normalized depth via `div ..., v2.w` (here v2.x / v2.w) and multiplies by v2.z in the patch
// - writes diffuse (o0.xyz) and specular (o1.xyz)
const char* kUnshadowedPsSrc = R"(
cbuffer LightCb : register(b0) {
    float4 pad0[4];
    float4 lightViewPos;
    float4 lightColour;
};
cbuffer CommonBuf2 : register(b12) {
    float4 cb12Pad[4];
    float4 viewI[4];
};
struct PSOut {
    float4 o0 : SV_Target0;
    float4 o1 : SV_Target1;
};
PSOut main(float4 pos : SV_Position, float4 v1 : TEXCOORD0, float4 v2 : TEXCOORD1) {
    float nd = v2.x / v2.w;
    float k = saturate(1.0 + 1e-6 * (lightViewPos.x + viewI[3].y + nd + v2.z));
    float3 c = lightColour.rgb * k;

    PSOut o;

    o.o0 = float4(c, 1.0);
    o.o1 = float4(c, 1.0);
    return o;
}
)";

const char* kShadowedPsSrc = R"(
cbuffer LightCb : register(b0) {
    float4 lightViewPos;
    float4 lightColour;
    float4 cShadowMatrix[4];
};
cbuffer CommonBuf2 : register(b12) {
    float4 cb12Pad[4];
    float4 viewI[4];
};
float4 main(float4 pos : SV_Position, float4 v1 : TEXCOORD0, float4 v2 : TEXCOORD1) : SV_Target0 {
    float nd = v2.x / v2.w;
    return float4(lightColour.rgb + 0.0 * (lightViewPos.x + cShadowMatrix[0].x + viewI[0].x + nd), 1.0);
}
)";

struct LightCbData {
    float pad0[16];
    float lightViewPos[4];
    float lightColour[4];
};

struct CommonCb12Data {
    float pad[16];
    float viewI[16];  // row-major 4x4 at cb12[4..7]
};

bool Compile(const char* src, const char* target, ComPtr<ID3DBlob>& out) {
    ComPtr<ID3DBlob> err;
    const HRESULT hr = D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, "main", target,
                                  D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &out, &err);
    if (FAILED(hr)) {
        printf("  FAIL: D3DCompile(%s): %s\n", target, err ? (const char*)err->GetBufferPointer() : "?");
        return false;
    }
    return true;
}

}  // namespace

int RunCockpitLights() {
    printf("Cockpit headlight fix smoke (--cockpit-lights)\n");
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                   D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr))
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                               D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr) || !dev || !ctx) {
        printf("  FAIL: D3D11CreateDevice failed\n");
        return 1;
    }

    int failures = 0;
    auto check = [&](bool ok, const char* msg) {
        printf("  %s: %s\n", ok ? "ok  " : "FAIL", msg);
        if (!ok) ++failures;
    };

    ComPtr<ID3DBlob> vsBlob, unshBlob, shadBlob;
    if (!Compile(kVsSrc, "vs_5_0", vsBlob) || !Compile(kUnshadowedPsSrc, "ps_5_0", unshBlob) ||
        !Compile(kShadowedPsSrc, "ps_5_0", shadBlob))
        return 1;

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> unshPs, shadPs;
    check(SUCCEEDED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs)),
          "create VS");
    check(SUCCEEDED(dev->CreatePixelShader(unshBlob->GetBufferPointer(), unshBlob->GetBufferSize(), nullptr, &unshPs)),
          "create unshadowed light PS");
    check(SUCCEEDED(dev->CreatePixelShader(shadBlob->GetBufferPointer(), shadBlob->GetBufferSize(), nullptr, &shadPs)),
          "create shadowed light PS");

    qvfr::lights::Shutdown();
    qvfr::lights::OnPixelShaderMade(unshPs.Get(), unshBlob->GetBufferPointer(), unshBlob->GetBufferSize());
    qvfr::lights::OnPixelShaderMade(shadPs.Get(), shadBlob->GetBufferPointer(), shadBlob->GetBufferSize());

    // 1. Disabled config leaves Active() false.
    qvfr::WritableCfg().cockpitLightFix = false;
    qvfr::lights::OnFrameStart();
    qvfr::lights::BeginPhase2();
    check(!qvfr::lights::Active(), "disabled: lights::Active() is false");
    qvfr::lights::EndPhase2();

    // 2. Enabled: swaps unshadowed PS to patched twin and restores on AfterDraw.
    qvfr::WritableCfg().cockpitLightFix = true;
    qvfr::lights::OnFrameStart();
    qvfr::lights::BeginPhase2();
    check(qvfr::lights::Active(), "enabled in Phase2: lights::Active() is true");

    ctx->PSSetShader(unshPs.Get(), nullptr, 0);
    qvfr::lights::BeforeDraw(ctx.Get());
    ComPtr<ID3D11PixelShader> twinPs;
    ctx->PSGetShader(&twinPs, nullptr, nullptr);
    check(twinPs && twinPs.Get() != unshPs.Get(), "unshadowed PS swapped to valid DXBC-patched twin");
    qvfr::lights::AfterDraw(ctx.Get());
    ComPtr<ID3D11PixelShader> restoredPs;
    ctx->PSGetShader(&restoredPs, nullptr, nullptr);
    check(restoredPs.Get() == unshPs.Get(), "AfterDraw restores original PS");

    // 3. Shadowed PS is not patched.
    ctx->PSSetShader(shadPs.Get(), nullptr, 0);
    qvfr::lights::BeforeDraw(ctx.Get());
    ComPtr<ID3D11PixelShader> afterShad;
    ctx->PSGetShader(&afterShad, nullptr, nullptr);
    check(afterShad.Get() == shadPs.Get(), "shadowed PS (cShadowMatrix) left untouched");
    qvfr::lights::AfterDraw(ctx.Get());

    // 4. Cross-thread draw while render thread is in Phase2 is ignored.
    ComPtr<ID3D11DeviceContext> defCtx;
    if (SUCCEEDED(dev->CreateDeferredContext(0, &defCtx)) && defCtx) {
        bool workerUntouched = false;
        std::thread worker([&] {
            defCtx->PSSetShader(unshPs.Get(), nullptr, 0);
            qvfr::lights::BeforeDraw(defCtx.Get());
            ComPtr<ID3D11PixelShader> p;
            defCtx->PSGetShader(&p, nullptr, nullptr);
            workerUntouched = (p.Get() == unshPs.Get());
            qvfr::lights::AfterDraw(defCtx.Get());
        });
        worker.join();
        check(workerUntouched, "cross-thread BeforeDraw ignored during Phase2");
    }

    // 5. Render 3 physical cases with the twin PS to verify depth fade & world-space height math.
    D3D11_TEXTURE2D_DESC td{};
    td.Width = 1;
    td.Height = 1;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> rt0, rt1, stage0, stage1;
    dev->CreateTexture2D(&td, nullptr, &rt0);
    dev->CreateTexture2D(&td, nullptr, &rt1);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&td, nullptr, &stage0);
    dev->CreateTexture2D(&td, nullptr, &stage1);
    ComPtr<ID3D11RenderTargetView> rtv0, rtv1;
    dev->CreateRenderTargetView(rt0.Get(), nullptr, &rtv0);
    dev->CreateRenderTargetView(rt1.Get(), nullptr, &rtv1);

    auto makeCb = [&](UINT bytes) {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = bytes;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ComPtr<ID3D11Buffer> b;
        dev->CreateBuffer(&bd, nullptr, &b);
        return b;
    };
    ComPtr<ID3D11Buffer> vsCb = makeCb(16);
    ComPtr<ID3D11Buffer> psCb0 = makeCb(sizeof(LightCbData));
    ComPtr<ID3D11Buffer> psCb12 = makeCb(sizeof(CommonCb12Data));

    auto evalCase = [&](float depthM, const float lightPos[3], const float viewI[16], float out0[4], float out1[4]) {
        // v2 = (depthM / 10.0, 0, 10.0, 1.0) -> nd = depthM/10.0, |nd * v2.z| = depthM meters.
        const float v2[4] = {depthM / 10.0f, 0.0f, 10.0f, 1.0f};
        LightCbData lcb{};
        memcpy(lcb.lightViewPos, lightPos, 12);
        lcb.lightColour[0] = 0.8f;
        lcb.lightColour[1] = 0.6f;
        lcb.lightColour[2] = 0.4f;
        lcb.lightColour[3] = 1.0f;
        CommonCb12Data c12{};
        memcpy(c12.viewI, viewI, sizeof(c12.viewI));
        ctx->UpdateSubresource(vsCb.Get(), 0, nullptr, v2, 0, 0);
        ctx->UpdateSubresource(psCb0.Get(), 0, nullptr, &lcb, 0, 0);
        ctx->UpdateSubresource(psCb12.Get(), 0, nullptr, &c12, 0, 0);

        ID3D11RenderTargetView* rtvs[2] = {rtv0.Get(), rtv1.Get()};
        ctx->OMSetRenderTargets(2, rtvs, nullptr);
        D3D11_VIEWPORT vp{0, 0, 1, 1, 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ID3D11Buffer* vb = vsCb.Get();
        ctx->VSSetConstantBuffers(0, 1, &vb);
        ctx->PSSetShader(unshPs.Get(), nullptr, 0);
        ID3D11Buffer* pb0 = psCb0.Get();
        ID3D11Buffer* pb12 = psCb12.Get();
        ctx->PSSetConstantBuffers(0, 1, &pb0);
        ctx->PSSetConstantBuffers(12, 1, &pb12);

        qvfr::lights::BeforeDraw(ctx.Get());
        ctx->Draw(3, 0);
        qvfr::lights::AfterDraw(ctx.Get());

        ctx->CopyResource(stage0.Get(), rt0.Get());
        ctx->CopyResource(stage1.Get(), rt1.Get());
        D3D11_MAPPED_SUBRESOURCE m0{}, m1{};
        if (SUCCEEDED(ctx->Map(stage0.Get(), 0, D3D11_MAP_READ, 0, &m0))) {
            memcpy(out0, m0.pData, 16);
            ctx->Unmap(stage0.Get(), 0);
        }
        if (SUCCEEDED(ctx->Map(stage1.Get(), 0, D3D11_MAP_READ, 0, &m1))) {
            memcpy(out1, m1.pData, 16);
            ctx->Unmap(stage1.Get(), 0);
        }
    };

    const float idViewI[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    // Case A: inside cockpit (1.0 m), rear car headlight at eye level (worldDeltaY = 0) -> faded to 0.
    const float carLight[3] = {0.0f, 0.0f, -5.0f};
    float o0[4]{}, o1[4]{};
    evalCase(1.0f, carLight, idViewI, o0, o1);
    check(std::fabs(o0[0]) < 1e-4f && std::fabs(o1[0]) < 1e-4f,
          "cockpit depth 1.0 m + car headlight (y=0) -> diffuse & specular faded to 0");

    // Case B: outside cockpit (3.0 m), car headlight -> full 100% preserved.
    evalCase(3.0f, carLight, idViewI, o0, o1);
    check(std::fabs(o0[0] - 0.8f) < 1e-3f && std::fabs(o1[0] - 0.8f) < 1e-3f,
          "outside cockpit 3.0 m + car headlight -> 100% preserved");

    // Case C: inside cockpit (1.0 m), overhead track lamp (worldDeltaY = +4.0 m) with 45 deg pitched head!
    // viewI row 1 = (0, cos45, -sin45, 0), row 2 = (0, sin45, cos45, 0); light at view (0, 4*cos45, 4*sin45) -> worldY = +4.0 m.
    const float c45 = 0.70710678f;
    const float pitchedViewI[16] = {1, 0, 0, 0, 0, c45, -c45, 0, 0, c45, c45, 0, 0, 0, 0, 1};
    const float overheadLight[3] = {0.0f, 4.0f * c45, 4.0f * c45};
    evalCase(1.0f, overheadLight, pitchedViewI, o0, o1);
    check(std::fabs(o0[0] - 0.8f) < 1e-3f && std::fabs(o1[0] - 0.8f) < 1e-3f,
          "cockpit depth 1.0 m + overhead lamp (worldY=+4 m, 45 deg pitched head) -> 100% preserved");

    qvfr::lights::EndPhase2();
    qvfr::lights::Shutdown();
    printf("cockpit-lights smoke: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
