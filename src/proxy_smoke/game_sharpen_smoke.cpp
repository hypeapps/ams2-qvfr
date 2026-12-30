// --game-sharpen: the game's sharpen draw while the mod sharpens the focus (windscreen.h) on a WARP device, without
// SteamVR and without the proxy DLL. A stand-in for the game's sharpen shader (recognised by its constant sharp_strength)
// draws a made-up HDR image. Checks, called directly and through the D3D11 hooks the mod uses in the game (sun_fx.h):
// - focus_sharpening off, or on in outer: the draw is the game's;
// - on in focus: the image comes out as it is, in every draw of the group;
// - the game's pixel shader and resources are bound again after the draw; the debug layer stays quiet.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "common.h"
#include "sun_fx.h"
#include "windscreen.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;

constexpr int kW = 96, kH = 64;

constexpr char kHlsl[] = R"(
Texture2D<float4> sceneMap_tex : register(t0);
SamplerState sceneMap_state : register(s0);
cbuffer Globals : register(b0) { float sharp_strength; };
void VS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
    uv = float2(id & 1, id >> 1) * 2;
    pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 Game(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    return sceneMap_tex.Sample(sceneMap_state, uv) * (sharp_strength + 2);
}
)";

struct Pixel {
    float r, g, b, a;
};
using Image = std::vector<Pixel>;

// Dark and bright blocks beside each other, fine stripes, a ramp and noise.
Image Scene() {
    Image img((size_t)kW * kH);
    unsigned seed = 7;
    for (int y = 0; y < kH; ++y)
        for (int x = 0; x < kW; ++x) {
            seed = seed * 1664525u + 1013904223u;
            const float noise = 0.8f + 0.4f * (float)(seed >> 16 & 0xFF) / 255.0f;
            float v = x < 32 ? ((x / 8 + y / 8) & 1 ? 4000.0f : 2.0f) : x < 64 ? ((x & 1) ? 600.0f : 300.0f) : 10.0f + (float)y * 20;
            v *= noise;
            img[(size_t)y * kW + x] = {v, v * 0.7f, v * 0.4f, 1};
        }
    return img;
}

}  // namespace

int RunGameSharpen() {
    using namespace qvfr;
    printf("Game sharpen smoke (%dx%d)\n", kW, kH);
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    const bool debugLayer = SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_DEBUG,
                                                        nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx));
    if (!debugLayer && FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                                &dev, nullptr, &ctx))) {
        printf("D3D11CreateDevice failed\n");
        return 1;
    }
    ComPtr<ID3D11InfoQueue> info;
    if (debugLayer) dev.As(&info);
    int failures = 0;
    const auto expect = [&](bool ok, const char* what) {
        printf("  %s: %s\n", what, ok ? "OK" : "WRONG");
        if (!ok) ++failures;
    };

    ComPtr<ID3DBlob> vc, pc;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> game;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Buffer> constants, other;
    ComPtr<ID3D11ShaderResourceView> otherView;
    CD3D11_SAMPLER_DESC sd{CD3D11_DEFAULT()};
    CD3D11_BUFFER_DESC cd(16, D3D11_BIND_CONSTANT_BUFFER), od(4, D3D11_BIND_SHADER_RESOURCE);
    const float zero[4] = {};
    const D3D11_SUBRESOURCE_DATA zeros{zero, 0, 0};
    const CD3D11_SHADER_RESOURCE_VIEW_DESC ov(D3D11_SRV_DIMENSION_BUFFER, DXGI_FORMAT_R32_FLOAT, 0, 1);
    CD3D11_TEXTURE2D_DESC td(DXGI_FORMAT_R32G32B32A32_FLOAT, kW, kH, 1, 1, D3D11_BIND_RENDER_TARGET);
    ComPtr<ID3D11Texture2D> target, stage;
    ComPtr<ID3D11RenderTargetView> rtv;
    bool made = SUCCEEDED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, "game_sharpen_smoke", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vc, nullptr)) &&
                SUCCEEDED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, "game_sharpen_smoke", nullptr, nullptr, "Game", "ps_5_0", 0, 0, &pc, nullptr)) &&
                SUCCEEDED(dev->CreateVertexShader(vc->GetBufferPointer(), vc->GetBufferSize(), nullptr, &vs)) &&
                SUCCEEDED(dev->CreatePixelShader(pc->GetBufferPointer(), pc->GetBufferSize(), nullptr, &game)) &&
                SUCCEEDED(dev->CreateSamplerState(&sd, &sampler)) && SUCCEEDED(dev->CreateBuffer(&cd, &zeros, &constants)) &&
                SUCCEEDED(dev->CreateBuffer(&od, &zeros, &other)) &&
                SUCCEEDED(dev->CreateShaderResourceView(other.Get(), &ov, &otherView)) &&
                SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &target)) &&
                SUCCEEDED(dev->CreateRenderTargetView(target.Get(), nullptr, &rtv));
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    made = made && SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &stage));
    if (!made) {
        printf("  setup failed\n");
        return 1;
    }
    windscreen::OnPixelShaderMade(game.Get(), pc->GetBufferPointer(), pc->GetBufferSize());

    bool handled = false, restored = true, hooked = false;
    // One eye group with `draws` sharpen draws, as the game's hooks see it; the last one's picture.
    const auto run = [&](const Image& img, bool focus, int draws) {
        ComPtr<ID3D11Texture2D> src;
        ComPtr<ID3D11ShaderResourceView> srv;
        const CD3D11_TEXTURE2D_DESC d(DXGI_FORMAT_R32G32B32A32_FLOAT, kW, kH, 1, 1);
        const D3D11_SUBRESOURCE_DATA data{img.data(), kW * sizeof(Pixel), 0};
        Image out((size_t)kW * kH);
        if (FAILED(dev->CreateTexture2D(&d, &data, &src)) || FAILED(dev->CreateShaderResourceView(src.Get(), nullptr, &srv))) return out;
        const D3D11_VIEWPORT vp{0, 0, (float)kW, (float)kH, 0, 1};
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(game.Get(), nullptr, 0);
        ctx->PSSetSamplers(0, 1, sampler.GetAddressOf());
        ctx->PSSetConstantBuffers(0, 1, constants.GetAddressOf());
        ctx->PSSetShaderResources(0, 1, srv.GetAddressOf());
        ctx->PSSetShaderResources(1, 1, otherView.GetAddressOf());
        ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ctx->RSSetViewports(1, &vp);
        windscreen::BeginGroup(focus);
        if (hooked) ctx->PSSetShader(game.Get(), nullptr, 0);
        if (!hooked) windscreen::OnPixelShaderSet(game.Get());
        for (int i = 0; i < draws; ++i) {
            const float clear[4] = {-1, -1, -1, -1};
            ctx->ClearRenderTargetView(rtv.Get(), clear);
            handled = !hooked &&
                      windscreen::OnDraw(ctx.Get(), [](void* c) { static_cast<ID3D11DeviceContext*>(c)->Draw(3, 0); }, ctx.Get());
            if (!handled) ctx->Draw(3, 0);
            ComPtr<ID3D11PixelShader> ps;
            ComPtr<ID3D11ShaderResourceView> one;
            ctx->PSGetShader(&ps, nullptr, nullptr);
            ctx->PSGetShaderResources(1, 1, &one);
            restored = restored && ps == game && one == otherView;
        }
        windscreen::EndGroup();
        windscreen::OnPixelShaderSet(nullptr);
        ctx->CopyResource(stage.Get(), target.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            for (int y = 0; y < kH; ++y)
                memcpy(&out[(size_t)y * kW], static_cast<const BYTE*>(m.pData) + (size_t)y * m.RowPitch, kW * sizeof(Pixel));
            ctx->Unmap(stage.Get(), 0);
        }
        return out;
    };
    // The largest difference as a share of the wanted value.
    const auto worst = [](const Image& got, const Image& want) {
        float w = 0;
        for (size_t i = 0; i < got.size(); ++i)
            for (float Pixel::*v : {&Pixel::r, &Pixel::g, &Pixel::b})
                w = std::max(w, std::fabs(got[i].*v - want[i].*v) / std::max(want[i].*v, 1e-6f));
        return w;
    };

    Config& cfg = WritableCfg();
    const Config was = cfg;
    const Image scene = Scene();
    Image games = scene;
    for (Pixel& p : games) p = {p.r * 2, p.g * 2, p.b * 2, p.a * 2};
    for (const bool hooks : {false, true}) {
        hooked = hooks;
        if (hooks && !sunfx::TestInstall(dev.Get(), ctx.Get())) {
            expect(false, "D3D11 hooks installed");
            break;
        }
        printf("  %s\n", hooks ? "through the D3D11 hooks" : "called directly");
        const uint64_t before = windscreen::SharpenSkips();
        cfg.focusSharpening = false;
        expect(worst(run(scene, true, 1), games) < 1e-5f, "off, focus: the game's draw");
        cfg.focusSharpening = true;
        expect(worst(run(scene, false, 1), games) < 1e-5f && windscreen::SharpenSkips() == before, "on, outer: the game's draw");
        expect(worst(run(scene, true, 2), scene) < 1e-5f && windscreen::SharpenSkips() == before + 2,
               "on, focus: the image as it is, in both draws");
    }
    expect(restored, "the game's shader and resource slot 1 back after each draw");
    cfg = was;
    constexpr char none[] = "-";
    windscreen::OnPixelShaderMade(game.Get(), none, sizeof(none));
    windscreen::Shutdown();
    ctx->ClearState();

    const UINT64 msgs = info ? info->GetNumStoredMessages() : 0;
    for (UINT64 i = 0; i < msgs && i < 8; ++i) {
        SIZE_T len = 0;
        info->GetMessage(i, nullptr, &len);
        std::vector<char> buf(len);
        auto* msg = reinterpret_cast<D3D11_MESSAGE*>(buf.data());
        if (SUCCEEDED(info->GetMessage(i, msg, &len))) printf("  debug layer: %s\n", msg->pDescription);
    }
    printf("  debug layer: %s, %llu message(s)\n", debugLayer ? "on" : "not available", (unsigned long long)msgs);
    if (msgs) ++failures;
    printf("Game sharpen smoke: %s\n", failures ? "FAILED" : "OK");
    return failures ? 1 : 0;
}
