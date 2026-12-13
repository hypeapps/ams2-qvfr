// Frame generation's warp: the generated frame is the game's frame N with every pixel moved on along the game's motion
// vectors, to the moment it is shown. Per eye, on the composed image (compose.h):
//   push maps    one per view (outer, focus), at its vectors' size: how far each texel moves on in the eye's pixels. The
//                vectors hold the head's own motion and, in focus, the move of its window: both are taken out first,
//                since the runtime turns the generated frame with the head (it goes out with frame N's pose).
//   landing maps per view: for each texel the nearest content that stands there in the generated frame. The search below
//                starts from the pixel's own push, so it would never find a car that drives over the background, and
//                would leave the car's old outline where it uncovered the background.
//                With the eye's own move since frame N (drift) the near things move by it too.
//   the eye      for each pixel the place in frame N its content comes from (kIterations fixed-point steps). Where
//                surfaces at different distances meet or land, each moves by its own push, the nearer over the farther;
//                what one uncovered shows the background beside it. Where the search does not settle or where the content
//                did not follow its vector since the frame before (a shadow on the road), frame N's own pixel is
//                blended in.
//   tone         frame N's, at half size, for the next frame's comparison.
//   flow         with UseFlow and a graphics card that has it (framegen_flow.h): the motion of the pixels themselves, for
//                what the game's vectors miss (a fence's mesh and cables, a banner on the windscreen).
// The inline functions are the same math on the CPU, checked against the shader by qvfr_proxy_smoke --framegen-warp.
//
// Only D3D11 and the standard library here: no OpenVR, OpenXR, hooks or settings. Nothing is made before the first Draw;
// the pipeline is left as it was. Render thread only.
//
// Ported from Sim-QVFR (src/layer/framegen_warp.h, framegen.cpp), PolyForm Noncommercial License 1.0.0, with its
// defaults; the landing maps and the optical flow are ours.
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace qvfr::fgwarp {

// ---------------------------------------------------------------- the math

inline constexpr float kFraction = 0.5f;          // without timing: half of the vectors' span
inline constexpr float kMotionLimit = 0.10f;      // the longest push, a share of the eye's width
inline constexpr int kSuppression = 90;           // artifact suppression, 0 (off) to 100
inline constexpr int kIterations = 3;
inline constexpr float kStill = 0.01f;            // px: a shorter push leaves the pixel as it is
inline constexpr float kColourMismatch = 0.25f;   // luma change from which frame N's own pixel is blended in

struct Vec2 {
    float x = 0, y = 0;
};
// Tangents are in the order left, right, up, down.
struct Geometry {
    float outTan[4] = {}, viewTan[4] = {};  // the eye's (the submitted FOV), the view's
    float outW = 0, outH = 0;               // the eye's pixels
    float viewW = 0, viewH = 0;             // the view's
};

// The share of the vectors' span to push by: the generated frame's time past frame N over the time between the game's
// last two frames.
inline float FractionOf(int64_t pastN, int64_t gameInterval, float lo, float hi, float unknown) {
    if (pastN <= 0 || gameInterval <= 0) return unknown;
    return (float)std::clamp((double)pastN / (double)gameInterval, (double)lo, (double)hi);
}
inline float Fraction(int64_t pastN, int64_t gameInterval) {
    return FractionOf(pastN, gameInterval, 0.35f, 0.65f, kFraction);
}
// The generated frame stands in for a late frame of the game, two refreshes past frame N.
inline float FractionLate(int64_t pastN, int64_t gameInterval) {
    return FractionOf(pastN, gameInterval, 0.5f, 1.0f, 0.75f);
}

// Eye pixel (x, y) -> the view's uv.
inline Vec2 ViewUv(const Geometry& g, float x, float y) {
    const float tx = g.outTan[0] + x / g.outW * (g.outTan[1] - g.outTan[0]);
    const float ty = g.outTan[2] - y / g.outH * (g.outTan[2] - g.outTan[3]);
    return {(tx - g.viewTan[0]) / (g.viewTan[1] - g.viewTan[0]), (g.viewTan[2] - ty) / (g.viewTan[2] - g.viewTan[3])};
}
// The view's pixels -> the eye's.
inline Vec2 VectorScale(const Geometry& g) {
    return {((g.viewTan[1] - g.viewTan[0]) / g.viewW) * (g.outW / (g.outTan[1] - g.outTan[0])),
            ((g.viewTan[2] - g.viewTan[3]) / g.viewH) * (g.outH / (g.outTan[2] - g.outTan[3]))};
}
// The push for a vector (the eye's pixels, towards the frame before).
inline Vec2 Push(Vec2 v, float fraction, float limitPx) {
    Vec2 f{-fraction * v.x, -fraction * v.y};
    const float len = std::hypot(f.x, f.y);
    if (limitPx > 0 && len > limitPx) f = {f.x * limitPx / len, f.y * limitPx / len};
    return f;
}

struct Thresholds {
    bool on = false;
    float residualPx = 0, motionPx = 0, depthRatio = 0;
};
inline Thresholds ThresholdsOf(int suppression) {
    const float s = (float)std::clamp(suppression, 0, 100) / 100.0f;
    return {s > 0, 6.0f + (0.75f - 6.0f) * s, 48.0f + (2.0f - 48.0f) * s, 3.0f + (1.1f - 3.0f) * s};
}
inline float Smoothstep(float e0, float e1, float x) {
    const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}
// Frame N's own pixel's share: the search unsettled, or the pixel uncovered (its push and its source's apart, the source
// farther away).
inline float Blend(float residual, float apartPx, float depthRatio, const Thresholds& t) {
    if (!t.on) return 0;
    const float unsettled = Smoothstep(t.residualPx * 0.5f, t.residualPx * 1.5f, residual);
    const float apart = Smoothstep(t.motionPx * 0.5f, t.motionPx * 1.5f, apartPx);
    const float farther = Smoothstep(1 + (t.depthRatio - 1) * 0.5f, 1 + (t.depthRatio - 1) * 1.5f, depthRatio);
    return std::max(unsettled, apart * farther);
}

struct Sample {
    Vec2 from;        // where frame N is read
    float blend = 0;  // frame N's own pixel's share
};
// The search for eye pixel q's source, `push(p)` the push at p.
template <class PushAt, class DistanceAt>
Sample Gather(Vec2 q, const PushAt& push, const DistanceAt& distance, const Thresholds& t) {
    const Vec2 fq = push(q);
    if (std::hypot(fq.x, fq.y) < kStill) return {q, 0};
    Vec2 p = q;
    for (int i = 0; i < kIterations; ++i) {
        const Vec2 f = push(p);
        p = {q.x - f.x, q.y - f.y};
    }
    const Vec2 fp = push(p);
    const float apart = std::hypot(fp.x - fq.x, fp.y - fq.y);
    const float ratio = apart > t.motionPx * 0.5f ? distance(p) / std::max(distance(q), 1e-6f) : 1.0f;
    return {p, Blend(std::hypot(p.x + fp.x - q.x, p.y + fp.y - q.y), apart, ratio, t)};
}

// An eye's pose in a space: the orientation (x, y, z, w) and the position in metres.
struct Pose {
    float q[4] = {0, 0, 0, 1};
    float p[3] = {};
};
// Rows: the eye's frame -> the space.
inline void PoseMatrix(const Pose& pose, float m[9]) {
    const float x = pose.q[0], y = pose.q[1], z = pose.q[2], w = pose.q[3];
    m[0] = 1 - 2 * (y * y + z * z), m[1] = 2 * (x * y - z * w), m[2] = 2 * (x * z + y * w);
    m[3] = 2 * (x * y + z * w), m[4] = 1 - 2 * (x * x + z * z), m[5] = 2 * (y * z - x * w);
    m[6] = 2 * (x * z - y * w), m[7] = 2 * (y * z + x * w), m[8] = 1 - 2 * (x * x + y * y);
}
// The eye's own motion between two frames: the frame of now -> the frame of before.
struct Head {
    float turn[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // rows
    float move[3] = {};                          // now's place in before's frame, metres
};
inline Head HeadOf(const Pose& now, const Pose& before) {
    float n[9], b[9];
    PoseMatrix(now, n);
    PoseMatrix(before, b);
    Head h;
    const float d[3] = {now.p[0] - before.p[0], now.p[1] - before.p[1], now.p[2] - before.p[2]};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) h.turn[r * 3 + c] = b[r] * n[c] + b[3 + r] * n[3 + c] + b[6 + r] * n[6 + c];
        h.move[r] = b[r] * d[0] + b[3 + r] * d[1] + b[6 + r] * d[2];
    }
    return h;
}
// The vector a still point at the view's pixel (x, y) has from the head's motion alone, like the game's: in the view's
// pixels, towards the frame before. `distance` along the view's forward axis, 1e30 without depth.
inline Vec2 HeadVector(const Head& h, const float (&tan)[4], const float (&prevTan)[4], float w, float hgt, float x,
                       float y, float distance) {
    const float d[3] = {tan[0] + x / w * (tan[1] - tan[0]), tan[2] - y / hgt * (tan[2] - tan[3]), -1};
    float r[3];
    for (int i = 0; i < 3; ++i) {
        r[i] = h.turn[i * 3] * d[0] + h.turn[i * 3 + 1] * d[1] + h.turn[i * 3 + 2] * d[2];
        if (distance < 1e29f) r[i] += h.move[i] / distance;
    }
    if (r[2] > -1e-6f) return {};
    return {(r[0] / -r[2] - prevTan[0]) / (prevTan[1] - prevTan[0]) * w - x,
            (prevTan[2] - r[1] / -r[2]) / (prevTan[2] - prevTan[3]) * hgt - y};
}

// ---------------------------------------------------------------- the draw

// A view's inputs (framegen_inputs.h), held so they outlive the game's frame.
struct ViewSource {
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motion, depth;
    uint32_t w = 0, h = 0;
    float depthTerms[2] = {};  // depth = terms[0] + terms[1] / metres
    float jitter[2] = {};
    float tan[4] = {}, prevTan[4] = {};  // this frame's, the frame before's
    bool headInVectors = true;           // the vectors hold the head's motion
};
struct EyeSource {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> colour;  // the composed eye
    uint32_t w = 0, h = 0;
    float tan[4] = {};
    ViewSource outer, focus;
    bool hasFocus = false;  // the focus view's own vectors in its window, else outer's there too
    float feather = 0;      // the window's soft edge, a share of it
    Pose pose, before;      // this frame's, the frame before's
    // How far the eye has moved on since this frame when the generated one is shown, in the eye's frame (metres). That one
    // then goes out from there: pose's place moved by as much, its orientation kept.
    float drift[3] = {};
    int64_t time = 0, beforeTime = 0;  // their display times (they name the frames the tone belongs to)
};

using LogFn = void (*)(const char* line);
void SetLog(LogFn fn);

// Shaders and resources are there (made by the first call).
bool Ready(ID3D11DeviceContext* c);
void UseFlow(bool on);  // the optical flow where there is one; off by default
void UseSharp(bool on);  // the moved pixels read by Catmull-Rom, not bilinear; on by default
// Optional, for both eyes before the first Draw: the flow unit then works on them while the GPU draws.
bool Prepare(ID3D11DeviceContext* c, int eye, const EyeSource& s, DXGI_FORMAT format);
// Eye `eye` (0, 1) moved on by `fraction` of its vectors into `target` (the eye's size, `format` castable from the
// colour's). False: not drawn, the target is as it was.
bool Draw(ID3D11DeviceContext* c, int eye, const EyeSource& s, ID3D11Texture2D* target, DXGI_FORMAT format,
          float fraction);

struct Stats {
    uint64_t drawn = 0, withFocus = 0, checked = 0, failed = 0;  // eyes; checked: with the frame before's tone
    uint64_t withFlow = 0;
    uint64_t bytes = 0;                                          // this module's textures now
};
Stats GetStats();
void ForgetViews();  // the views of the images drawn from and to: one of them is about to go
void Release();      // frame generation off, device change, shutdown

}  // namespace qvfr::fgwarp
