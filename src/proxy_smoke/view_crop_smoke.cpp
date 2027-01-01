// qvfr_proxy_smoke --view-crop: what the game and the compositor get with a view crop (view_crop.h), against a made-up
// IVRSystem with the Dream Air's eyes, on a WARP device.
#include <d3d11.h>
#include <openvr.h>  // 0.9.12
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <vector>

#include "common.h"
#include "generated/wrappers_0912.h"
#include "view_crop.h"

using Microsoft::WRL::ComPtr;

namespace qvfr {
void TraceCall(int, int) {}
}  // namespace qvfr

namespace {

int g_bad = 0;
void Check(bool ok, const char* what) {
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_bad;
}
bool Near(double a, double b) { return std::fabs(a - b) < 1e-3; }

constexpr float kEyes[2][4] = {{-1.37856f, 1.15212f, -1.05537f, 1.05537f}, {-1.15212f, 1.37856f, -1.05537f, 1.05537f}};

class FakeSystem final : public vr::gen::SystemWrapBase {
public:
    FakeSystem() : SystemWrapBase(nullptr) {}
    void GetRecommendedRenderTargetSize(uint32_t* w, uint32_t* h) override { *w = 600, *h = 500; }
    void GetProjectionRaw(vr::EVREye eye, float* l, float* r, float* t, float* b) override {
        const float* e = kEyes[eye];
        *l = e[0], *r = e[1], *t = e[2], *b = e[3];
    }
    vr::HmdMatrix44_t GetProjectionMatrix(vr::EVREye eye, float, float, vr::EGraphicsAPIConvention) override {
        const float* e = kEyes[eye];
        vr::HmdMatrix44_t m{};
        m.m[0][0] = 2 / (e[1] - e[0]), m.m[0][2] = (e[1] + e[0]) / (e[1] - e[0]);
        m.m[1][1] = 2 / (e[3] - e[2]), m.m[1][2] = (e[3] + e[2]) / (e[3] - e[2]);
        return m;
    }
};

}  // namespace

int RunViewCrop() {
    namespace vc = qvfr::viewcrop;
    printf("View crop (view_crop.h)\n");
    FakeSystem sys;
    qvfr::Config& c = qvfr::WritableCfg();
    const qvfr::Config was = c;
    c.expMode = qvfr::ExpMode::Off;
    c.crop = false;
    c.cropTop = 20, c.cropBottom = 10, c.cropOuter = 10, c.cropInner = 0;
    uint32_t w = 600, h = 500;
    vc::AdjustSize(&sys, &w, &h);
    Check(!vc::On() && w == 600 && h == 500, "off: the sides alone change nothing");
    vc::Shutdown();

    c.crop = true;
    vc::AdjustSize(&sys, &w, &h);
    Check(vc::On() && w == 540 && h == 350, "the game's size is the cropped view's");
    for (int i = 0; i < 2; ++i) {
        const vr::EVREye eye = i ? vr::Eye_Right : vr::Eye_Left;
        vr::HmdMatrix44_t m = sys.GetProjectionMatrix(eye, 0.1f, 100, vr::API_DirectX);
        vc::AdjustProjectionMatrix(&sys, eye, m);
        float l = 0, r = 0, t = 0, b = 0;
        sys.GetProjectionRaw(eye, &l, &r, &t, &b);
        vc::AdjustProjectionRaw(&sys, eye, &l, &r, &t, &b);
        const float width = kEyes[i][1] - kEyes[i][0], height = kEyes[i][3] - kEyes[i][2];
        Check(Near(l, kEyes[i][0] + (i ? 0 : 0.1 * width)) && Near(r, kEyes[i][1] - (i ? 0.1 * width : 0)) &&
                  Near(b, kEyes[i][3] - 0.2 * height) && Near(t, kEyes[i][2] + 0.1 * height),
              i ? "right eye: cropped on its right, the top and the bottom" : "left eye: cropped on its left, the top and the bottom");
        Check(Near(m.m[0][0], 2 / (r - l)) && Near(m.m[0][2], (r + l) / (r - l)) && Near(m.m[1][1], 2 / (b - t)) &&
                  Near(m.m[1][2], (b + t) / (b - t)),
              "the matrix has the same tangents");
    }
    c.cropTop = 0;
    qvfr::focus::Views v;
    Check(vc::ReadViews(&sys, v) && v.gridH == 350 && v.fullW == 600 && v.fullH == 500,
          "a crop changed while the game runs waits for its next start");

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    const std::vector<uint32_t> px(270 * 175, 0xFF6496C8u);  // a menu at half the view's size
    D3D11_TEXTURE2D_DESC d{};
    d.Width = 270, d.Height = 175;
    d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    const D3D11_SUBRESOURCE_DATA init{px.data(), 270 * 4, 0};
    ComPtr<ID3D11Texture2D> menu;
    if (dev) dev->CreateTexture2D(&d, &init, &menu);
    for (int i = 0; i < 2 && menu; ++i) {
        const vr::Texture_t tex{menu.Get(), vr::API_DirectX, vr::ColorSpace_Auto};
        const vr::VRTextureBounds_t given{0, 0, 1, 1};
        const vr::VRTextureBounds_t* bounds = &given;
        vr::Texture_t storage{};
        Check(vc::Pad(i, &tex, true, bounds, storage) == &tex && bounds == &given, "a composed eye goes out as it is");
        const vr::Texture_t* out = vc::Pad(i, &tex, false, bounds, storage);
        bool right = out == &storage && !bounds;
        if (right) {
            auto* t = static_cast<ID3D11Texture2D*>(out->handle);
            t->GetDesc(&d);
            right = d.Width == 600 && d.Height == 500 && d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS;
            d.Usage = D3D11_USAGE_STAGING, d.BindFlags = 0, d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> read;
            dev->CreateTexture2D(&d, nullptr, &read);
            ctx->CopyResource(read.Get(), t);
            D3D11_MAPPED_SUBRESOURCE m{};
            right = right && SUCCEEDED(ctx->Map(read.Get(), 0, D3D11_MAP_READ, 0, &m));
            const uint32_t x0 = i ? 0 : 60;
            for (uint32_t y = 0; right && y < d.Height; ++y)
                for (uint32_t x = 0; x < d.Width; ++x) {
                    const uint32_t p = ((const uint32_t*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch))[x];
                    const bool in = x >= x0 && x < x0 + 540 && y >= 100 && y < 450;
                    right = right && p == (in ? 0xFF6496C8u : 0xFF000000u);
                }
        }
        Check(right, "an eye without a composition: the whole eye, the image in its place, black around it");
    }
    Check(menu != nullptr, "a WARP device");
    vc::Shutdown();
    Check(!vc::On(), "off after the session");
    c = was;
    printf(g_bad ? "FAILED: %d\n" : "OK\n", g_bad);
    return g_bad ? 1 : 0;
}
