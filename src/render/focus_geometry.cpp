#include "focus_geometry.h"

#include <algorithm>
#include <cmath>

#include "common.h"

namespace qvfr::focus {

bool Compute(const Views& v, float sizeX, float sizeY, float cx, float cy, const char* who, Geometry& g) {
    g = Geometry{};
    g.gridW = v.gridW;
    g.gridH = v.gridH;
    if (g.gridW < 64 || g.gridH < 64) {
        Log("%s: SteamVR size %u x %u is not usable", who, g.gridW, g.gridH);
        return false;
    }
    g.fullW = v.fullW ? v.fullW : v.gridW;
    g.fullH = v.fullH ? v.fullH : v.gridH;
    g.focusW = std::max(16u, (uint32_t)std::lround(sizeX * g.fullW));
    g.focusH = std::max(16u, (uint32_t)std::lround(sizeY * g.fullH));
    g.focusW = std::min(g.focusW, g.gridW);
    g.focusH = std::min(g.focusH, g.gridH);

    for (int i = 0; i < 2; ++i) {
        Eye& e = g.eye[i];
        e.l = v.eye[i].l;
        e.r = v.eye[i].r;
        e.t = v.eye[i].t;
        e.b = v.eye[i].b;
        e.cutX = v.eye[i].cutX;
        e.cutY = v.eye[i].cutY;
        if (!(e.r > e.l) || !(e.b > e.t)) {
            Log("%s: unexpected projection (%s eye) l %.5f r %.5f t %.5f b %.5f", who, i ? "right" : "left", e.l, e.r, e.t,
                e.b);
            return false;
        }
        Place(g, e, cx, cy);
    }
    return true;
}

void Place(const Geometry& g, Eye& e, float cx, float cy) {
    const double densX = g.gridW / (double)(e.r - e.l);  // pixels per tangent unit
    const double densY = g.gridH / (double)(e.b - e.t);
    const double ccx = std::clamp((double)cx, (double)e.l, (double)e.r);
    const double ccy = std::clamp((double)cy, (double)e.t, (double)e.b);
    long x0 = std::lround((ccx - e.l) * densX - g.focusW / 2.0);
    long y0 = std::lround((e.b - ccy) * densY - g.focusH / 2.0);
    x0 = std::clamp(x0, 0L, (long)(g.gridW - g.focusW));
    y0 = std::clamp(y0, 0L, (long)(g.gridH - g.focusH));
    e.x0 = (uint32_t)x0;
    e.y0 = (uint32_t)y0;
    e.fl = (float)(e.l + x0 / densX);
    e.fr = (float)(e.l + (x0 + g.focusW) / densX);
    e.fb = (float)(e.b - y0 / densY);
    e.ft = (float)(e.b - (y0 + g.focusH) / densY);
}

// NDC x = -1 is tangent l and +1 is r; NDC y = +1 is tangent b (the upper edge, see the header) and -1 is t.
void NdcToTangent(const Eye& e, float ndcX, float ndcY, float& cx, float& cy) {
    cx = e.l + (ndcX + 1) * 0.5f * (e.r - e.l);
    cy = e.t + (ndcY + 1) * 0.5f * (e.b - e.t);
}

}  // namespace qvfr::focus
