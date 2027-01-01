#include "view_crop.h"

#include <d3d11.h>

#include <atomic>
#include <mutex>

#include "clones.h"
#include "common.h"
#include "compose.h"
#include "vr_system.h"

namespace qvfr::viewcrop {

namespace {

std::mutex g_m;
bool g_tried = false;
focus::Views g_views;            // the cropped ones; set before g_on
std::atomic<bool> g_on{false};
bool g_padLogged = false, g_noPadLogged = false;

bool Ready(vr::IVRSystem* real) {
    std::lock_guard lock(g_m);
    if (g_tried || !real) return g_on;
    g_tried = true;
    const Config& c = Cfg();
    const Sides s{c.cropTop, c.cropBottom, c.cropOuter, c.cropInner};
    if (!c.crop || !s.On() || c.expMode != ExpMode::Off) return false;
    focus::Views full;
    if (!vrsystem::ReadViews(real, "View crop", full)) return false;
    bool usable = full.gridW >= 64 && full.gridH >= 64;
    for (const focus::Frustum& e : full.eye) usable = usable && e.r > e.l && e.b > e.t;
    if (!usable) {
        Log("View crop: off, the runtime's eyes are not usable (%u x %u)", full.gridW, full.gridH);
        return false;
    }
    g_views = Crop(full, s);
    g_on = true;
    const focus::Views& v = g_views;
    Log("View crop: top %d%%, bottom %d%%, outer %d%%, inner %d%%: the game renders %u x %u of the eye's %u x %u pixels "
        "(%.0f%%); the headset gets the whole eye, black outside", s.top, s.bottom, s.outer, s.inner, v.gridW, v.gridH,
        v.fullW, v.fullH, 100.0 * v.gridW * v.gridH / ((double)v.fullW * v.fullH));
    for (int i = 0; i < 2; ++i) {
        const focus::Frustum &a = full.eye[i], &b = v.eye[i];
        Log("View crop: %s eye from (%u, %u): l %.5f r %.5f t %.5f b %.5f -> l %.5f r %.5f t %.5f b %.5f",
            i ? "right" : "left", b.cutX, b.cutY, a.l, a.r, a.t, a.b, b.l, b.r, b.t, b.b);
    }
    return true;
}

const focus::Frustum& Eye(vr::EVREye eye) { return g_views.eye[eye == vr::Eye_Right ? 1 : 0]; }

}  // namespace

bool On() { return g_on.load(std::memory_order_acquire); }

bool ReadViews(vr::IVRSystem* real, focus::Views& v) {
    if (!Ready(real)) return vrsystem::ReadViews(real, "Quad", v);
    v = g_views;
    return true;
}

void AdjustSize(vr::IVRSystem* real, uint32_t* w, uint32_t* h) {
    if (!Ready(real) || !w || !h) return;
    *w = g_views.gridW;
    *h = g_views.gridH;
}

void AdjustProjectionMatrix(vr::IVRSystem* real, vr::EVREye eye, vr::HmdMatrix44_t& m) {
    if (!Ready(real)) return;
    const focus::Frustum& e = Eye(eye);
    m.m[0][0] = 2 / (e.r - e.l);
    m.m[0][2] = (e.r + e.l) / (e.r - e.l);
    m.m[1][1] = 2 / (e.b - e.t);
    m.m[1][2] = (e.b + e.t) / (e.b - e.t);
}

void AdjustProjectionRaw(vr::IVRSystem* real, vr::EVREye eye, float* l, float* r, float* t, float* b) {
    if (!Ready(real) || !l || !r || !t || !b) return;
    const focus::Frustum& e = Eye(eye);
    *l = e.l;
    *r = e.r;
    *t = e.t;
    *b = e.b;
}

void AdjustGaze(float (&left)[2], float (&right)[2]) {
    if (!On()) return;
    ToCropped(g_views, 0, left);
    ToCropped(g_views, 1, right);
}

const vr::Texture_t* Pad(int eye, const vr::Texture_t* tex, bool composed, const vr::VRTextureBounds_t*& bounds,
                         vr::Texture_t& storage) {
    if (composed || !On() || !tex || !tex->handle || tex->eType != vr::API_DirectX) return tex;
    const vr::Texture_t* out = tex;
    Guarded("view crop (pad)", [&] {
        ID3D11Texture2D* image = nullptr;
        if (FAILED(static_cast<IUnknown*>(tex->handle)->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&image)) || !image)
            return;
        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* ctx = nullptr;
        image->GetDevice(&dev);
        if (dev) dev->GetImmediateContext(&ctx);
        compose::Layout l;
        l.gridW = g_views.gridW;
        l.gridH = g_views.gridH;
        l.fullW = g_views.fullW;
        l.fullH = g_views.fullH;
        l.cutX = g_views.eye[eye].cutX;
        l.cutY = g_views.eye[eye].cutY;
        const float whole[4] = {0, 0, 1, 1};
        const float given[4] = {bounds ? bounds->uMin : 0, bounds ? bounds->vMin : 0, bounds ? bounds->uMax : 1,
                                bounds ? bounds->vMax : 1};
        ID3D11Texture2D* padded = nullptr;
        if (ctx) {
            const clones::RawScope ours;  // the mod's hooks leave this drawing alone
            padded = compose::Pad(ctx, eye, image, bounds ? given : whole, l);
        }
        if (padded) {
            storage = *tex;
            storage.handle = padded;
            out = &storage;
            bounds = nullptr;
        }
        if (!(padded ? g_padLogged : g_noPadLogged)) {
            (padded ? g_padLogged : g_noPadLogged) = true;
            Log("View crop: %s eye without the composition: %s", eye ? "right" : "left",
                padded ? "drawn into the whole eye, black outside" : "the image could not be padded, the headset stretches it");
        }
        if (ctx) ctx->Release();
        if (dev) dev->Release();
        image->Release();
    });
    return out;
}

void Shutdown() {
    std::lock_guard lock(g_m);
    if (g_on) Guarded("view crop (release)", [] { compose::Release(); });
    g_on = false;
    g_tried = false;
    g_padLogged = g_noPadLogged = false;
}

}  // namespace qvfr::viewcrop
