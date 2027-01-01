// The view crop ([crop]): the game gets a narrower field of view, each side of the eye on its own, so it never renders
// what a helmet or the headset's edge hides. The cropped view keeps its pixel density, and the focus window its size.
//
// An OpenVR game can only hand over the whole eye: the compositor lays the image it gets over the eye's full field of
// view, whatever part the game drew, and so do OpenXR runtimes whose field of view is fixed (Quest Link). So every image
// goes out at the whole eye's size, the cropped view in its place and black around it. The composition draws it there
// itself (quad::EyeLayout::fullW); Pad does it for the images that go out without a composition (menus, outer only).
//
// The game asks for its size and projection once, so the crop of the game's start stays until the next one.
#pragma once

#include <openvr.h>  // 0.9.12

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "focus_geometry.h"

namespace qvfr::viewcrop {

inline constexpr int kMaxPercent = 40;  // per side, so an axis keeps at least a fifth

// Shares of the eye's size in tangents, in percent; outer is the temple side, inner the nose side.
struct Sides {
    int top = 0, bottom = 0, outer = 0, inner = 0;
    bool On() const { return top > 0 || bottom > 0 || outer > 0 || inner > 0; }
};

// The part of the runtime's eyes `full` that stays. The cuts are whole pairs of pixels, so the cropped grid's pixels are
// the full one's and its frusta end on their edges.
inline focus::Views Crop(const focus::Views& full, const Sides& s) {
    const auto cut = [](int percent, uint32_t size) {
        return 2 * (uint32_t)std::lround(std::clamp(percent, 0, kMaxPercent) * (double)size / 200);
    };
    const uint32_t top = cut(s.top, full.gridH), bottom = cut(s.bottom, full.gridH);
    const uint32_t outer = cut(s.outer, full.gridW), inner = cut(s.inner, full.gridW);
    focus::Views v = full;
    v.fullW = full.gridW;
    v.fullH = full.gridH;
    v.gridW = full.gridW - outer - inner;
    v.gridH = full.gridH - top - bottom;
    for (int i = 0; i < 2; ++i) {
        const focus::Frustum& f = full.eye[i];
        focus::Frustum& e = v.eye[i];
        e.cutX = i ? inner : outer;
        e.cutY = top;
        const double perX = (f.r - f.l) / (double)full.gridW, perY = (f.b - f.t) / (double)full.gridH;
        e.l = (float)(f.l + e.cutX * perX);
        e.r = (float)(f.l + (e.cutX + v.gridW) * perX);
        e.b = (float)(f.b - e.cutY * perY);  // b is the upper edge (focus_geometry.h)
        e.t = (float)(f.b - (e.cutY + v.gridH) * perY);
    }
    return v;
}

// NDC of the runtime's whole eye -> of the cropped view (x right, y up).
inline void ToCropped(const focus::Views& v, int eye, float (&ndc)[2]) {
    const double x = (ndc[0] + 1) / 2 * v.fullW - v.eye[eye].cutX, y = (1 - ndc[1]) / 2 * v.fullH - v.eye[eye].cutY;
    ndc[0] = (float)(2 * x / v.gridW - 1);
    ndc[1] = (float)(1 - 2 * y / v.gridH);
}

// Without a crop the calls below change nothing. The first one with the backend's IVRSystem
// decides the crop of the VR session.
bool ReadViews(vr::IVRSystem* real, focus::Views& v);  // vrsystem::ReadViews, cropped
void AdjustSize(vr::IVRSystem* real, uint32_t* w, uint32_t* h);
void AdjustProjectionMatrix(vr::IVRSystem* real, vr::EVREye eye, vr::HmdMatrix44_t& m);
void AdjustProjectionRaw(vr::IVRSystem* real, vr::EVREye eye, float* l, float* r, float* t, float* b);
bool On();
// The gaze of a frame (NDC of the whole eyes) for quad::SetGaze.
void AdjustGaze(float (&left)[2], float (&right)[2]);
// Submit, render thread: `tex` as the whole eye when it is a D3D11 image of the cropped view (`composed`: it is the
// composition's, already whole); `storage` then holds the new texture, which goes out without bounds.
const vr::Texture_t* Pad(int eye, const vr::Texture_t* tex, bool composed, const vr::VRTextureBounds_t*& bounds,
                         vr::Texture_t& storage);
void Shutdown();  // VR_Shutdown

}  // namespace qvfr::viewcrop
