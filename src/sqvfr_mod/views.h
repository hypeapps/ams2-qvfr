// The mod's sizes and the atlas layout, plain maths without D3D11 (tested by qvfr_sqvfr_mod_test).
#pragma once

#include <cstdint>

namespace sqvfr_mod {

// The scale on outer's size the core offers the game: the game's targets hold the larger of outer and focus in each
// axis (outer, focus and focusHeight: SqvfrLayout's linear scales of the native eye). At least 1, below 16.
double OfferScale(double outer, double focus, double focusHeight);

// A session's sizes from what the core offered the game (outer x scale) and the launch layout. One of outer and focus
// renders at the game's size, as in the standalone release: when neither fits it (the scale is one for both axes, the
// focus box's shape differs from the eye's), the one with fewer pixels to add takes it (`grown`).
struct SessionSizes {
    bool ok = false;
    uint32_t nativeW = 0, nativeH = 0;  // the native eye (the 1:1 grid)
    uint32_t gameW = 0, gameH = 0;      // the game's eye targets: the size offered
    uint32_t outerW = 0, outerH = 0;
    uint32_t focusW = 0, focusH = 0;
    const char* grown = "";  // "outer" or "focus": taken up to the game's size; "" when one already had it
};
SessionSizes SizesFromOffer(uint32_t offeredW, uint32_t offeredH, double outer, double focus, double focusHeight,
                            double scale);

// The atlas: outer L | outer R over focus L | focus R. view[v] in pixels, uv[v] = u0, v0, du, dv in SDK order (0-1
// outer L/R, 2-3 focus L/R).
struct Rect {
    uint32_t x = 0, y = 0, w = 0, h = 0;
};
struct AtlasLayout {
    uint32_t width = 0, height = 0;
    Rect view[4];
    float uv[4][4] = {};
};
// `outer` and `focus`: width and height of each eye's views. `outerOnly`: no focus row, each focus view is the window
// `window[e]` (x, y, w, h as shares of the outer view) inside its eye's outer view; `focus` unused.
AtlasLayout LayoutAtlas(const uint32_t outer[2][2], const uint32_t focus[2][2], bool outerOnly, const float window[2][4]);

}  // namespace sqvfr_mod
