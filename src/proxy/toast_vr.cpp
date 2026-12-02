// The toast through the backend's IVROverlay (OpenComposite makes it a quad layer): relative to the headset, the
// picture in a texture on the game's device. Render thread only; a fault turns the toast off for the session (logged).
#include <windows.h>

#include <d3d11.h>
#include <openvr.h>  // 0.9.12

#include <algorithm>

#include "common.h"
#include "gpu.h"
#include "toast.h"
#include "wrappers.h"

namespace qvfr::toast {

namespace {

constexpr char kOverlayKey[] = "ams2qvfr.toast";

struct VrState {
    vr::VROverlayHandle_t handle = vr::k_ulOverlayHandleInvalid;
    bool created = false, shown = false, failed = false, faulted = false, logged = false;
    ID3D11Texture2D* tex = nullptr;
    uint32_t gen = 0;
    uint64_t serial = 0;  // the message in the texture
    uint32_t width = 0, height = 0;
    double startMs = 0;  // when it was first shown
    float alpha = -1;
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
        Log("ERROR: exception 0x%08lX in the toast (%s); it is off for the session", code, where);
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
    d.Width = kMaxWidth;
    d.Height = kMaxHeight;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const HRESULT hr = dev ? dev->CreateTexture2D(&d, nullptr, &g.tex) : E_FAIL;
    if (dev) dev->Release();
    if (FAILED(hr)) {
        Log("Toast: texture failed (0x%08lX); the toast is off for the session", (unsigned long)hr);
        g.failed = true;
        return false;
    }
    return true;
}

bool EnsureOverlay(vr::IVROverlay* ov) {
    if (g.created) return true;
    vr::EVROverlayError e = ov->CreateOverlay(kOverlayKey, "QVFR toast", &g.handle);
    if (e == vr::VROverlayError_KeyInUse) e = ov->FindOverlay(kOverlayKey, &g.handle);
    if (e != vr::VROverlayError_None) {
        Log("Toast: CreateOverlay failed (error %d); the toast is off for the session", (int)e);
        g.failed = true;
        return false;
    }
    g.created = true;
    g.alpha = -1;
    Log("Toast: IVROverlay %s (0x%llX), head locked %.2f m ahead", kOverlayKey, (unsigned long long)g.handle,
        kDistanceM);
    return true;
}

// Upright and straight ahead (OpenComposite draws overlays upright).
void Place(vr::IVROverlay* ov) {
    vr::HmdMatrix34_t m{};
    m.m[0][0] = m.m[1][1] = m.m[2][2] = 1;
    m.m[1][3] = kUpM;
    m.m[2][3] = -kDistanceM;
    ov->SetOverlayWidthInMeters(g.handle, kMaxWidthM * (float)g.width / (float)kMaxWidth);
    const vr::EVROverlayError e =
        ov->SetOverlayTransformTrackedDeviceRelative(g.handle, vr::k_unTrackedDeviceIndex_Hmd, &m);
    if (e != vr::VROverlayError_None) Log("Toast: head-relative transform failed (error %d)", (int)e);
}

void Tick() {
    if (g.failed) return;
    vr::IVROverlay* ov = wrap::RealOverlay();
    const auto msg = Latest();
    ID3D11DeviceContext* ctx = gpu::Context();
    if (!msg || !ctx || !ov) {
        Hide(ov);
        return;
    }
    const double now = NowMs();
    if (msg->serial != g.serial) {
        if (!EnsureTexture(ctx) || !EnsureOverlay(ov)) return;
        uint32_t w = 0, h = 0;
        const std::vector<uint32_t> rgba = Render(msg->title, msg->text, w, h);
        g.serial = msg->serial;
        if (rgba.empty()) {
            Log("Toast: no picture (GDI failed)");
            Hide(ov);
            return;
        }
        const D3D11_BOX box{0, 0, 0, w, h, 1};
        ctx->UpdateSubresource(g.tex, 0, &box, rgba.data(), w * 4, 0);
        g.width = w;
        g.height = h;
        const vr::VRTextureBounds_t b{0, 0, (float)w / (float)kMaxWidth, (float)h / (float)kMaxHeight};
        ov->SetOverlayTextureBounds(g.handle, &b);
        vr::Texture_t t{g.tex, vr::API_DirectX, vr::ColorSpace_Gamma};
        ov->SetOverlayTexture(g.handle, &t);
        Place(ov);
        g.startMs = now;
    }
    if (!g.created || !g.height) return;
    const double age = now - g.startMs;
    if (age >= kShowMs + kFadeMs) {
        Hide(ov);
        return;
    }
    const float alpha = age <= kShowMs ? 1.0f : (float)(1 - (age - kShowMs) / kFadeMs);
    if (alpha != g.alpha) {
        ov->SetOverlayAlpha(g.handle, alpha);
        g.alpha = alpha;
    }
    if (!g.shown) {
        ov->ShowOverlay(g.handle);
        g.shown = true;
        if (!g.logged) Log("Toast: first message shown (%u x %u px)", g.width, g.height);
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

}  // namespace qvfr::toast
