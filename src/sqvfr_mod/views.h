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

// The render library's image check over the atlas: texture uv = offset + w * scale for w = 0..1 over the focus window,
// in the focus view (all of it: the core shows the whole view) and in its eye's outer view. outerUv, focusUv: the views'
// places in the atlas (u0, v0, du, dv); window: the focus window as x, y, w, h shares of the outer view.
struct CheckWindow {
    float focusOffset[2] = {}, focusScale[2] = {};
    float outerOffset[2] = {}, outerScale[2] = {};
};
CheckWindow ImageCheckWindow(const float outerUv[4], const float focusUv[4], const float window[4]);

// The angle in radians between the eyes' orientations (quaternions x, y, z, w, as OpenXR gives the views), the head's
// turn being the same in both. Negative when one is not a rotation (an untracked view's zeros).
double EyesTurn(const float q0[4], const float q1[4]);
// Below this the eyes look the same way (about half a degree, as the standalone proxy's check of eye-to-head rotations).
constexpr double kEyesParallelRad = 0.01;

// A point given as tangents off the eye's axis (x right, y up) as NDC of the eye's full projection, whose edges are
// fov's tangents: left, right, up, down (left and down negative). The core's box centres come as tangents, the render
// library places the focus window from NDC.
void TangentToNdc(const float fov[4], float tanX, float tanY, float ndc[2]);

// The focus boxes jumped between two placements: either eye's centre (NDC) moved more than a quarter of the box's width
// or height. focusX, focusY: the box as shares of the eye's image (2 x share in NDC).
bool BoxJump(const float (&was)[2][2], const float (&now)[2][2], double focusX, double focusY);

// Whether the mod tells the core's frame generation it has motion vectors (SqvfrFramegenCaps::vectors), from each
// frame's outer views: on at the first frame with fresh vectors in both, off once none came for kOffMs (MSAA, a menu, a
// load), so the core keeps the full rate instead of 2x with the real frame shown twice.
class VectorsGate {
public:
    static constexpr double kOffMs = 3000;
    // A frame went to the core at `nowMs`; `fresh`: both outer views' vectors are this frame's. Returns whether the
    // answer changed.
    bool Note(bool fresh, double nowMs) {
        const bool was = on_;
        if (fresh) {
            lastFreshMs_ = nowMs;
            on_ = true;
        } else if (on_ && nowMs - lastFreshMs_ >= kOffMs) {
            on_ = false;
        }
        return on_ != was;
    }
    bool On() const { return on_; }

private:
    bool on_ = false;
    double lastFreshMs_ = 0;
};

// The frame records for the core, one per frame, taken in drawing order. A record the core did not take before the next
// frame's is dropped (counted): with the focus window moving every frame an older one would make the box swim.
template <class Record, int N = 2>
class RecordQueue {
public:
    // Frame `frame`'s record. Returns the records dropped (of earlier frames, not taken).
    int Push(uint64_t frame, const Record& r) {
        int dropped = 0;
        while (count_ && frame_[head_] < frame) {
            head_ = (head_ + 1) % N;
            --count_;
            ++dropped;
        }
        if (count_ == N) {
            head_ = (head_ + 1) % N;
            --count_;
            ++dropped;
        }
        const int i = (head_ + count_) % N;
        rec_[i] = r;
        frame_[i] = frame;
        ++count_;
        latest_ = r;
        haveLatest_ = true;
        return dropped;
    }
    bool Take(Record& r) {
        if (!count_) return false;
        r = rec_[head_];
        head_ = (head_ + 1) % N;
        --count_;
        return true;
    }
    bool Latest(Record& r) const {
        if (haveLatest_) r = latest_;
        return haveLatest_;
    }
    void Clear() { count_ = 0; }
    int Count() const { return count_; }

private:
    Record rec_[N] = {};
    uint64_t frame_[N] = {};
    int head_ = 0, count_ = 0;
    Record latest_{};
    bool haveLatest_ = false;
};

}  // namespace sqvfr_mod
