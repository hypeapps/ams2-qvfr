// --far-plane: the game's far plane (far_plane.h) and FSR's depth made with it (shaders/dlaa.hlsl CSFsrDepth) on a WARP
// device, without SteamVR, a GPU and the proxy DLL.
// - The far plane is taken from the camera velocity pass alone: its constants at an offset in a larger buffer, the
//   frame's first pass, another far plane in the next frame, another device.
// - FSR's depth of a linear depth with a known far plane, read as FSR reads it (near / depth), is the distance in metres
//   on the track (20 000 m) and with the camera of a loading session (1600 m); the fallbacks.
#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

#include "dlaa_fsr_depth_cs.h"  // kDlaaFsrDepthCS
#include "far_plane.h"

namespace {

using Microsoft::WRL::ComPtr;
using namespace qvfr;

constexpr float kNear = 0.015f, kTrack = 20000, kLoading = 1600;
constexpr UINT kW = 61, kH = 35;       // not a multiple of the thread group
constexpr UINT kOffset = 48;           // the pass's constants in their buffer, in vectors of 16 bytes

int g_bad = 0;
void Check(bool ok, const char* what) {
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_bad;
}

ComPtr<ID3D11Device> g_dev;
ComPtr<ID3D11DeviceContext> g_ctx;
ComPtr<ID3D11DeviceContext1> g_ctx1;

ComPtr<ID3D11Texture2D> Tex(DXGI_FORMAT fmt, UINT bind, const void* texels = nullptr) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = kW;
    d.Height = kH;
    d.MipLevels = d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.BindFlags = bind;
    const D3D11_SUBRESOURCE_DATA init{texels, kW * 4, 0};
    ComPtr<ID3D11Texture2D> t;
    g_dev->CreateTexture2D(&d, texels ? &init : nullptr, &t);
    return t;
}

ComPtr<ID3D11Buffer> Constants(const std::vector<float>& v) {
    D3D11_BUFFER_DESC d{};
    d.ByteWidth = (UINT)(v.size() * 4);
    d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    const D3D11_SUBRESOURCE_DATA init{v.data(), 0, 0};
    ComPtr<ID3D11Buffer> b;
    g_dev->CreateBuffer(&d, &init, &b);
    return b;
}

// A pass of the game as the draw hook sees it: the camera velocity pass, the objects' one (t1 bound) or another target.
enum class Pass { Camera, Objects, Colour };
void Bind(Pass pass, float farM) {
    std::vector<float> all(4 * 2 * kOffset, 777.0f);
    const float params[4] = {0.07f, farM, 0, 0};
    memcpy(&all[4 * kOffset], params, sizeof(params));
    const ComPtr<ID3D11Buffer> cb = Constants(all);
    const ComPtr<ID3D11Texture2D> target =
        Tex(pass == Pass::Colour ? DXGI_FORMAT_R11G11B10_FLOAT : DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET);
    const ComPtr<ID3D11Texture2D> depth = Tex(DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE);
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11ShaderResourceView> srv;
    g_dev->CreateRenderTargetView(target.Get(), nullptr, &rtv);
    g_dev->CreateShaderResourceView(depth.Get(), nullptr, &srv);
    ID3D11ShaderResourceView* srvs[2] = {srv.Get(), pass == Pass::Objects ? srv.Get() : nullptr};
    g_ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    g_ctx->PSSetShaderResources(0, 2, srvs);
    const UINT first = kOffset, num = 16;
    g_ctx1->PSSetConstantBuffers1(0, 1, cb.GetAddressOf(), &first, &num);
}
void Draw(Pass pass, float farM) {
    Bind(pass, farM);
    farplane::OnDraw(g_ctx.Get());
}

std::vector<float> Read(ID3D11Resource* r, UINT w, UINT h) {
    D3D11_MAPPED_SUBRESOURCE m{};
    std::vector<float> v((size_t)w * h);
    if (FAILED(g_ctx->Map(r, 0, D3D11_MAP_READ, 0, &m))) return {};
    for (UINT y = 0; y < h; ++y) memcpy(&v[(size_t)y * w], (const uint8_t*)m.pData + (size_t)y * m.RowPitch, w * 4);
    g_ctx->Unmap(r, 0);
    return v;
}

// The far plane the GPU has in farplane's buffer; 0 without one.
float GpuFar() {
    ID3D11Buffer* b = farplane::Buffer();
    if (!b) return 0;
    D3D11_BUFFER_DESC d{};
    b->GetDesc(&d);
    d.BindFlags = 0;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Buffer> s;
    g_dev->CreateBuffer(&d, nullptr, &s);
    g_ctx->CopyResource(s.Get(), b);
    const std::vector<float> v = Read(s.Get(), 4, 1);
    return v.size() == 4 ? v[1] : -1;
}

float Metres(UINT x, UINT y) { return 0.1f + 0.05f * x * y + 3.0f * y; }

// The largest relative error of near / FSR's depth against the distances times `scale`. The linear depth is made with
// `farM`; the far plane comes from `game` (cameraParams), or from `fixed` without it.
double DepthError(float farM, ID3D11Buffer* game, float fixed, double scale) {
    std::vector<float> z((size_t)kW * kH);
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 0; x < kW; ++x) z[(size_t)y * kW + x] = Metres(x, y) / farM;
    z[0] = 0;  // at the camera
    const ComPtr<ID3D11Texture2D> in = Tex(DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, z.data());
    const ComPtr<ID3D11Texture2D> out = Tex(DXGI_FORMAT_R32_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    ComPtr<ID3D11ComputeShader> cs;
    g_dev->CreateShaderResourceView(in.Get(), nullptr, &srv);
    g_dev->CreateUnorderedAccessView(out.Get(), nullptr, &uav);
    if (FAILED(g_dev->CreateComputeShader(kDlaaFsrDepthCS, sizeof(kDlaaFsrDepthCS), nullptr, &cs))) return 1e9;
    float useGame = 0;
    const uint32_t one = game != nullptr;
    memcpy(&useGame, &one, 4);
    const ComPtr<ID3D11Buffer> params = Constants({kNear, fixed, useGame, 0});
    ID3D11Buffer* cbs[2] = {params.Get(), game};
    g_ctx->CSSetShader(cs.Get(), nullptr, 0);
    g_ctx->CSSetConstantBuffers(3, 2, cbs);
    g_ctx->CSSetShaderResources(5, 1, srv.GetAddressOf());
    g_ctx->CSSetUnorderedAccessViews(2, 1, uav.GetAddressOf(), nullptr);
    g_ctx->Dispatch((kW + 7) / 8, (kH + 7) / 8, 1);
    g_ctx->ClearState();
    D3D11_TEXTURE2D_DESC d{};
    out->GetDesc(&d);
    d.BindFlags = 0;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> s;
    g_dev->CreateTexture2D(&d, nullptr, &s);
    g_ctx->CopyResource(s.Get(), out.Get());
    const std::vector<float> got = Read(s.Get(), kW, kH);
    if (got.empty() || got[0] != 1.0f) return 1e9;
    double worst = 0;
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 0; x < kW; ++x) {
            if (!x && !y) continue;
            const double want = Metres(x, y) * scale, have = kNear / (double)got[(size_t)y * kW + x];
            worst = std::max(worst, std::fabs(have - want) / want);
        }
    return worst;
}

bool MakeDevice(UINT flags) {
    const D3D_FEATURE_LEVEL want[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    g_ctx1.Reset();
    g_ctx.Reset();
    g_dev.Reset();
    return SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, want, 2, D3D11_SDK_VERSION, &g_dev,
                                       nullptr, &g_ctx)) &&
           SUCCEEDED(g_ctx.As(&g_ctx1));
}

int DebugMessages() {
    ComPtr<ID3D11InfoQueue> info;
    if (FAILED(g_dev.As(&info))) return 0;
    int bad = 0;
    for (UINT64 i = 0; i < info->GetNumStoredMessages(); ++i) {
        SIZE_T len = 0;
        info->GetMessage(i, nullptr, &len);
        std::vector<uint8_t> buf(len);
        auto* m = (D3D11_MESSAGE*)buf.data();
        if (FAILED(info->GetMessage(i, m, &len)) || m->Severity > D3D11_MESSAGE_SEVERITY_WARNING) continue;
        ++bad;
        printf("  D3D11: %s\n", m->pDescription);
    }
    return bad;
}

}  // namespace

int RunFarPlane() {
    UINT flags = D3D11_CREATE_DEVICE_DEBUG;
    if (!MakeDevice(flags) && !MakeDevice(flags = 0)) {
        printf("no WARP device\n");
        return 1;
    }
    printf("Far plane (WARP%s)\n", flags ? ", debug layer" : "");
    auto frame = [](uint32_t device) { farplane::OnFrameStart(g_ctx.Get(), device); };

    frame(1);
    Draw(Pass::Camera, kTrack);
    Check(!farplane::Wanted() && !farplane::Buffer(), "nothing is copied while nobody asks");

    farplane::Request(farplane::kTest, true);
    frame(1);
    Draw(Pass::Colour, 5000);
    Draw(Pass::Objects, 5000);
    Check(!farplane::Buffer(), "other passes are left alone");
    Draw(Pass::Camera, kTrack);
    Check(GpuFar() == kTrack, "the camera velocity pass's far plane, from its offset in the game's buffer");
    Draw(Pass::Camera, 5000);
    Check(GpuFar() == kTrack, "a second pass in the frame changes nothing");
    const double track = DepthError(kTrack, farplane::Buffer(), 123, 1);
    for (int i = 0; i < 100 && farplane::Metres() != kTrack; ++i) {
        g_ctx->Flush();
        Sleep(5);
        frame(1);
    }
    Check(farplane::Metres() == kTrack, "the CPU reads it for the log");

    frame(1);
    Draw(Pass::Camera, kLoading);
    Check(GpuFar() == kLoading, "another far plane in the next frame");
    const double loading = DepthError(kLoading, farplane::Buffer(), 123, 1);

    char what[160];
    snprintf(what, sizeof(what), "FSR's distances are metres with both far planes (error at most %.2g, %.2g)", track,
             loading);
    Check(track < 1e-5 && loading < 1e-5, what);
    Check(DepthError(kTrack, nullptr, kTrack, 1) < 1e-5, "without the game's far plane: the one given");
    Check(DepthError(kTrack, nullptr, 50000, 2.5) < 1e-5, "a given 50 000 m makes the track's distances 2.5 times as long");
    const ComPtr<ID3D11Buffer> zero = Constants({0, 0, 0, 0}),
                               nan = Constants({0, std::numeric_limits<float>::quiet_NaN(), 0, 0});
    Check(DepthError(kTrack, zero.Get(), kTrack, 1) < 1e-5 && DepthError(kTrack, nan.Get(), kTrack, 1) < 1e-5,
          "constants that are no camera's: the one given");

    int messages = DebugMessages();
    MakeDevice(flags);
    frame(2);
    Check(!farplane::Buffer() && farplane::Metres() == 0, "another device: the old one's buffers are gone");
    Draw(Pass::Camera, kLoading);
    Check(GpuFar() == kLoading, "the far plane on the new device");
    farplane::Request(farplane::kTest, false);
    Check(!farplane::Buffer(), "released when nobody asks");
    messages += DebugMessages();
    if (flags) Check(!messages, "no errors or warnings from the D3D11 debug layer");
    printf("Far plane: %s\n", g_bad ? "FAILED" : "ok");
    g_ctx1.Reset();
    g_ctx.Reset();
    g_dev.Reset();
    return g_bad ? 1 : 0;
}
