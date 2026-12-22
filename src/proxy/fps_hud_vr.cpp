// The performance overlay through the backend's IVROverlay (SteamVR; OpenComposite makes it a quad layer) when our
// OpenXR layer does not show it: relative to the headset at the same angles and size, the picture in a texture on the
// game's device. Render thread only; a fault turns this way off for the session (logged), nothing else.
#include <windows.h>

#include <d3d11.h>
#include <openvr.h>  // 0.9.12

#include <algorithm>
#include <cmath>

#include "common.h"
#include "fps_hud.h"
#include "framegen_vr.h"
#include "gpu.h"
#include "wrappers.h"

namespace qvfr::hud {

namespace {

constexpr char kOverlayKey[] = "ams2qvfr.performance";

struct VrState {
    vr::VROverlayHandle_t handle = vr::k_ulOverlayHandleInvalid;
    bool created = false, shown = false, failed = false, faulted = false, logged = false;
    ID3D11Texture2D* tex = nullptr;
    uint32_t gen = 0;
    uint64_t serial = 0;
    uint32_t width = 0, height = 0;
    float opacity = 1;
    float placed[4] = {-1000, -1000, -1000, -1000};  // last set: width in metres, degrees right and up, distance
};
VrState& g = *new VrState;  // never destroyed: no D3D11 calls at the DLL's unload

template <class F>
void Protect(const char* where, F&& f) {
    if (g.faulted) return;
    unsigned long code = 0;
    __try {
        f();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        g.faulted = true;
        Log("ERROR: exception 0x%08lX in the performance overlay (%s); its IVROverlay way is off for the session", code,
            where);
    }
}

void Hide(vr::IVROverlay* ov) {
    if (g.shown && ov) ov->HideOverlay(g.handle);
    g.shown = false;
}

bool EnsureTexture(ID3D11DeviceContext* ctx) {
    if (g.tex && g.gen == gpu::Generation()) return true;
    if (g.tex) g.tex->Release();
    g.tex = nullptr;
    g.serial = 0;
    g.gen = gpu::Generation();
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    D3D11_TEXTURE2D_DESC d{};
    d.Width = kWidth;
    d.Height = kMaxHeight;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const HRESULT hr = dev ? dev->CreateTexture2D(&d, nullptr, &g.tex) : E_FAIL;
    if (dev) dev->Release();
    if (FAILED(hr)) {
        Log("Performance overlay: texture failed (0x%08lX); the IVROverlay way is off for the session",
            (unsigned long)hr);
        g.failed = true;
        return false;
    }
    return true;
}

bool EnsureOverlay(vr::IVROverlay* ov) {
    if (g.created) return true;
    vr::EVROverlayError e = ov->CreateOverlay(kOverlayKey, "QVFR performance", &g.handle);
    if (e == vr::VROverlayError_KeyInUse) e = ov->FindOverlay(kOverlayKey, &g.handle);
    if (e != vr::VROverlayError_None) {
        Log("Performance overlay: CreateOverlay failed (error %d); the IVROverlay way is off for the session", (int)e);
        g.failed = true;
        return false;
    }
    ov->SetOverlayAlpha(g.handle, 1.0f);
    g.created = true;
    g.width = g.height = 0;
    g.opacity = 1;
    for (float& p : g.placed) p = -1000;
    Log("Performance overlay: IVROverlay %s (0x%llX), head locked", kOverlayKey, (unsigned long long)g.handle);
    return true;
}

// The same place as the OpenXR quad in VIEW space (PoseOf).
void Place(vr::IVROverlay* ov, const Settings& s) {
    const Angles at = AnglesOf(s);
    const float want[4] = {QuadWidthM(s, g.width), at.right, at.up, s.distanceM};
    if (std::equal(want, want + 4, g.placed)) return;
    std::copy(want, want + 4, g.placed);
    const Pose pose = PoseOf(s);
    vr::HmdMatrix34_t m{};
    for (int r = 0; r < 3; ++r) {
        for (int k = 0; k < 3; ++k) m.m[r][k] = pose.rot[r][k];
        m.m[r][3] = pose.pos[r];
    }
    ov->SetOverlayWidthInMeters(g.handle, want[0]);
    const vr::EVROverlayError e =
        ov->SetOverlayTransformTrackedDeviceRelative(g.handle, vr::k_unTrackedDeviceIndex_Hmd, &m);
    if (e != vr::VROverlayError_None) Log("Performance overlay: head-relative transform failed (error %d)", (int)e);
}

void Tick() {
    vr::IVROverlay* ov = wrap::RealOverlay();
    const Settings s = Shown();
    if (!s.enabled || g.failed || XrPresenting()) {
        Hide(ov);
        return;
    }
    const auto picture = Latest();
    ID3D11DeviceContext* ctx = gpu::Context();
    if (!picture || !ctx || !ov) {
        Hide(ov);
        return;
    }
    if (!EnsureTexture(ctx) || !EnsureOverlay(ov)) return;
    if (picture->serial != g.serial && picture->Valid()) {
        const D3D11_BOX box{0, 0, 0, picture->width, picture->height, 1};
        ctx->UpdateSubresource(g.tex, 0, &box, picture->rgba.data(), picture->width * 4, 0);
        g.serial = picture->serial;
        if (picture->width != g.width || picture->height != g.height) {
            g.width = picture->width;
            g.height = picture->height;
            const vr::VRTextureBounds_t b{0, 0, (float)g.width / (float)kWidth, (float)g.height / (float)kMaxHeight};
            ov->SetOverlayTextureBounds(g.handle, &b);
        }
        vr::Texture_t t{g.tex, vr::API_DirectX, vr::ColorSpace_Gamma};
        vr::EVROverlayError e{};
        if (!framegen::ovr::OverlayTexture(ov, g.handle, &t, e)) ov->SetOverlayTexture(g.handle, &t);
    }
    if (!g.height) return;
    Place(ov, s);
    if (const float opacity = Opacity(); std::fabs(opacity - g.opacity) > 0.01f || (opacity == 1 && g.opacity != 1)) {
        ov->SetOverlayAlpha(g.handle, opacity);
        g.opacity = opacity;
    }
    if (!g.shown) {
        ov->ShowOverlay(g.handle);
        g.shown = true;
        if (!g.logged) Log("Performance overlay: first IVROverlay picture shown");
        g.logged = true;
    }
}

}  // namespace

void OnSubmitVr() { Protect("frame", [] { Tick(); }); }

void ShutdownVr() {
    Protect("shutdown", [] {
        vr::IVROverlay* ov = wrap::RealOverlay();
        if (g.created && ov) ov->DestroyOverlay(g.handle);
        g.created = g.shown = false;
        g.handle = vr::k_ulOverlayHandleInvalid;
        if (g.tex) g.tex->Release();
        g.tex = nullptr;
        g.serial = 0;
        g.width = g.height = 0;
    });
}

}  // namespace qvfr::hud
