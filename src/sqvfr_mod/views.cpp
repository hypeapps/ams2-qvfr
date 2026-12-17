#include "views.h"

#include <algorithm>
#include <cmath>

namespace sqvfr_mod {

namespace {

double Kept(double share) { return share > 0 && share <= 1 ? share : 1.0; }

uint32_t Px(double v) { return static_cast<uint32_t>(std::clamp(std::lround(v), 16L, 16384L)); }

}  // namespace

bool Crop::On() const { return Kept(width) < 1 || Kept(height) < 1; }

double OfferScale(double outer, double focus, double focusHeight, Crop crop) {
    if (!(outer > 0)) return 1.0;
    const double s = std::max({1.0, focus / (outer * Kept(crop.width)), focusHeight / (outer * Kept(crop.height))});
    return std::isfinite(s) ? std::min(s, 15.99) : 1.0;
}

SessionSizes SizesFromOffer(uint32_t offeredW, uint32_t offeredH, double outer, double focus, double focusHeight,
                            double scale, Crop crop) {
    SessionSizes s;
    if (offeredW < 16 || offeredH < 16 || !(outer > 0) || !(focus > 0) || !(focusHeight > 0) || !(scale >= 1))
        return s;
    const double cw = Kept(crop.width), ch = Kept(crop.height);
    s.gridW = Px(offeredW / (outer * scale));
    s.gridH = Px(offeredH / (outer * scale));
    s.nativeW = Px(offeredW / (outer * cw * scale));
    s.nativeH = Px(offeredH / (outer * ch * scale));
    s.gameW = offeredW;
    s.gameH = offeredH;
    s.outerW = std::min(Px(s.gridW * outer), offeredW);
    s.outerH = std::min(Px(s.gridH * outer), offeredH);
    s.focusW = std::min(Px(s.nativeW * focus), offeredW);
    s.focusH = std::min(Px(s.nativeH * focusHeight), offeredH);
    const bool outerFits = s.outerW == s.gameW && s.outerH == s.gameH;
    const bool focusFits = s.focusW == s.gameW && s.focusH == s.gameH;
    if (!outerFits && !focusFits) {
        const uint64_t game = uint64_t{s.gameW} * s.gameH;
        const uint64_t focusPx = uint64_t{s.focusW} * s.focusH, outerPx = uint64_t{s.outerW} * s.outerH;
        const bool focusTakes = game - focusPx <= game - outerPx;
        const uint64_t taker = focusTakes ? focusPx : outerPx;
        if (crop.On() && static_cast<double>(game - taker) > kGrowWithCrop * static_cast<double>(taker)) {
            s.bothInClones = true;
        } else if (focusTakes) {
            s.focusW = s.gameW;
            s.focusH = s.gameH;
            s.grown = "focus";
        } else {
            s.outerW = s.gameW;
            s.outerH = s.gameH;
            s.grown = "outer";
        }
    }
    s.ok = true;
    return s;
}

bool SameView(const float (&a)[2][4], const float (&b)[2][4]) {
    for (int e = 0; e < 2; ++e)
        for (int k = 0; k < 4; ++k)
            if (!(std::fabs(a[e][k] - b[e][k]) <= 2e-3f)) return false;
    return true;
}

AtlasLayout LayoutAtlas(const uint32_t outer[2][2], const uint32_t focus[2][2], bool outerOnly,
                        const float window[2][4]) {
    AtlasLayout a;
    a.view[0] = {0, 0, outer[0][0], outer[0][1]};
    a.view[1] = {outer[0][0], 0, outer[1][0], outer[1][1]};
    const uint32_t outerRow = std::max(outer[0][1], outer[1][1]);
    a.width = outer[0][0] + outer[1][0];
    a.height = outerRow;
    if (!outerOnly) {
        a.view[2] = {0, outerRow, focus[0][0], focus[0][1]};
        a.view[3] = {focus[0][0], outerRow, focus[1][0], focus[1][1]};
        a.width = std::max(a.width, focus[0][0] + focus[1][0]);
        a.height = outerRow + std::max(focus[0][1], focus[1][1]);
    }
    if (!a.width || !a.height) return AtlasLayout{};
    const float W = static_cast<float>(a.width), H = static_cast<float>(a.height);
    for (int v = 0; v < 4; ++v) {
        const Rect& r = a.view[v];
        a.uv[v][0] = r.x / W;
        a.uv[v][1] = r.y / H;
        a.uv[v][2] = r.w / W;
        a.uv[v][3] = r.h / H;
    }
    if (outerOnly) {
        for (int e = 0; e < 2; ++e) {
            const Rect& o = a.view[e];
            a.uv[2 + e][0] = (o.x + window[e][0] * o.w) / W;
            a.uv[2 + e][1] = (o.y + window[e][1] * o.h) / H;
            a.uv[2 + e][2] = window[e][2] * o.w / W;
            a.uv[2 + e][3] = window[e][3] * o.h / H;
        }
    }
    return a;
}

CheckWindow ImageCheckWindow(const float outerUv[4], const float focusUv[4], const float window[4]) {
    CheckWindow w;
    for (int k = 0; k < 2; ++k) {
        w.focusOffset[k] = focusUv[k];
        w.focusScale[k] = focusUv[2 + k];
        w.outerOffset[k] = outerUv[k] + window[k] * outerUv[2 + k];
        w.outerScale[k] = window[2 + k] * outerUv[2 + k];
    }
    return w;
}

double EyesTurn(const float q0[4], const float q1[4]) {
    double n0 = 0, n1 = 0;
    for (int k = 0; k < 4; ++k) {
        n0 += double{q0[k]} * q0[k];
        n1 += double{q1[k]} * q1[k];
    }
    if (std::fabs(n0 - 1) > 0.1 || std::fabs(n1 - 1) > 0.1) return -1;
    // conj(q0) * q1: w = w0 w1 + v0.v1, v = w0 v1 - w1 v0 - v0 x v1.
    const double x0 = q0[0], y0 = q0[1], z0 = q0[2], w0 = q0[3];
    const double x1 = q1[0], y1 = q1[1], z1 = q1[2], w1 = q1[3];
    const double w = w0 * w1 + x0 * x1 + y0 * y1 + z0 * z1;
    const double x = w0 * x1 - w1 * x0 - (y0 * z1 - z0 * y1);
    const double y = w0 * y1 - w1 * y0 - (z0 * x1 - x0 * z1);
    const double z = w0 * z1 - w1 * z0 - (x0 * y1 - y0 * x1);
    return 2 * std::atan2(std::sqrt(x * x + y * y + z * z), std::fabs(w));
}

void TangentToNdc(const float fov[4], float tanX, float tanY, float ndc[2]) {
    const float w = fov[1] - fov[0], h = fov[2] - fov[3];
    ndc[0] = w != 0 ? (2 * tanX - (fov[0] + fov[1])) / w : 0;
    ndc[1] = h != 0 ? (2 * tanY - (fov[2] + fov[3])) / h : 0;
}

bool BoxJump(const float (&was)[2][2], const float (&now)[2][2], double focusX, double focusY) {
    for (int e = 0; e < 2; ++e)
        if (std::fabs(now[e][0] - was[e][0]) > 0.5 * focusX || std::fabs(now[e][1] - was[e][1]) > 0.5 * focusY)
            return true;
    return false;
}

}  // namespace sqvfr_mod
