// --framegen-warp: frame generation's warp (framegen_warp.h) on a WARP device, without SteamVR, a GPU and the proxy DLL.
// - The math on the CPU: the views' mapping, the push and its limit, the head's motion taken out of a
//   still world's vectors (poses projected point by point).
// - The shader against that math: made-up smooth vectors, an image whose colours are its pixels' places, so the output
//   says where each pixel came from.
// - Known motion: a box in front of a still background; a still world under a turning and moving head; a focus window
//   that moves with the gaze; focus's own vectors inside its window; a shadow that does not follow the road's vectors.
// - Another size, a still pixel bit for bit through the swapchain's sRGB format, bad inputs, the pipeline left as it
//   was, everything released.
#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

#include "framegen_warp.h"

namespace {

using Microsoft::WRL::ComPtr;
using namespace qvfr::fgwarp;

int g_bad = 0;
void Check(bool ok, const char* what) {
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_bad;
}

ComPtr<ID3D11Device> g_dev;
ComPtr<ID3D11DeviceContext> g_ctx;

struct Pixel {
    float r = 0, g = 0, b = 0, a = 1;
};

ComPtr<ID3D11Texture2D> Texture(UINT w, UINT h, DXGI_FORMAT fmt, const void* texels, UINT texelBytes) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    const D3D11_SUBRESOURCE_DATA init{texels, w * texelBytes, 0};
    ComPtr<ID3D11Texture2D> t;
    g_dev->CreateTexture2D(&d, texels ? &init : nullptr, &t);
    return t;
}

template <class T>
std::vector<T> Read(ID3D11Texture2D* t) {
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> s;
    g_dev->CreateTexture2D(&d, nullptr, &s);
    g_ctx->CopyResource(s.Get(), t);
    std::vector<T> px((size_t)d.Width * d.Height);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(g_ctx->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return {};
    for (UINT y = 0; y < d.Height; ++y)
        memcpy(&px[(size_t)y * d.Width], (const uint8_t*)m.pData + (size_t)y * m.RowPitch, d.Width * sizeof(T));
    g_ctx->Unmap(s.Get(), 0);
    return px;
}

// A view's vectors (its pixels) and distances by texel; the functions get the texel's centre without the jitter.
struct ViewData {
    uint32_t w = 0, h = 0;
    std::vector<Vec2> v;
    std::vector<float> metres;
    ViewSource src;
};
constexpr float kNear = 0.015f;
ViewData MakeView(uint32_t w, uint32_t h, const float (&tan)[4], const float (&prevTan)[4], const float (&jitter)[2],
                  const std::function<Vec2(float, float, float)>& motion,
                  const std::function<float(float, float)>& metres) {
    ViewData d;
    d.w = w;
    d.h = h;
    std::vector<float> depth;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const float px = x + 0.5f - jitter[0], py = y + 0.5f - jitter[1];
            const float z = metres(px, py);
            d.metres.push_back(z);
            depth.push_back(z < 1e29f ? kNear / z : 0);
            d.v.push_back(motion(px, py, z));
        }
    auto view = [](const ComPtr<ID3D11Texture2D>& t) {
        ComPtr<ID3D11ShaderResourceView> s;
        g_dev->CreateShaderResourceView(t.Get(), nullptr, &s);
        return s;
    };
    d.src.motion = view(Texture(w, h, DXGI_FORMAT_R32G32_FLOAT, d.v.data(), 8));
    d.src.depth = view(Texture(w, h, DXGI_FORMAT_R32_FLOAT, depth.data(), 4));
    d.src.w = w;
    d.src.h = h;
    d.src.depthTerms[1] = kNear;
    memcpy(d.src.jitter, jitter, sizeof(d.src.jitter));
    memcpy(d.src.tan, tan, sizeof(d.src.tan));
    memcpy(d.src.prevTan, prevTan, sizeof(d.src.prevTan));
    return d;
}

// The image whose colours are its pixels' places.
std::vector<Pixel> Places(uint32_t w, uint32_t h) {
    std::vector<Pixel> px;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) px.push_back({x + 0.5f, y + 0.5f, 0, 1});
    return px;
}
EyeSource MakeEye(uint32_t w, uint32_t h, const float (&tan)[4], const std::vector<Pixel>& image, const ViewData& outer) {
    EyeSource e;
    e.colour = Texture(w, h, DXGI_FORMAT_R32G32B32A32_FLOAT, image.data(), 16);
    e.w = w;
    e.h = h;
    memcpy(e.tan, tan, sizeof(e.tan));
    e.outer = outer.src;
    return e;
}
std::vector<Pixel> DrawEye(int eye, const EyeSource& s, float fraction) {
    ComPtr<ID3D11Texture2D> out = Texture(s.w, s.h, DXGI_FORMAT_R32G32B32A32_FLOAT, nullptr, 16);
    if (!Draw(g_ctx.Get(), eye, s, out.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, fraction)) return {};
    return Read<Pixel>(out.Get());
}

constexpr float kTan[4] = {-1.3448f, 1.1249f, 1.0307f, -1.0307f};  // the Dream Air's left eye
constexpr float kNoJitter[2] = {};

void Math() {
    printf(" the math\n");
    Geometry g;
    memcpy(g.outTan, kTan, sizeof(kTan));
    memcpy(g.viewTan, kTan, sizeof(kTan));
    g.outW = 400, g.outH = 300, g.viewW = 200, g.viewH = 100;
    const Vec2 uv = ViewUv(g, 100, 75), k = VectorScale(g);
    Check(std::fabs(uv.x - 0.25f) < 1e-5f && std::fabs(uv.y - 0.25f) < 1e-5f && std::fabs(k.x - 2) < 1e-5f &&
              std::fabs(k.y - 3) < 1e-5f,
          "a view with the eye's field of view: the same places, its vectors longer by the pixels");
    g.viewTan[0] = -0.5f, g.viewTan[1] = 0.5f;  // a window
    Check(std::fabs(VectorScale(g).x - 400 / (kTan[1] - kTan[0]) / 200) < 1e-5f && ViewUv(g, 1, 75).x < 0,
          "a window: by its pixels per tangent; outside it nothing");
    const Vec2 f = Push({10, -4}, 0.5f, 0), limited = Push({100, 0}, 0.5f, 20);
    Check(f.x == -5 && f.y == 2 && limited.x == -20 && limited.y == 0, "half on, against the vector; held to the limit");
    const Thresholds t = ThresholdsOf(90), off = ThresholdsOf(0);
    Check(t.on && !off.on && Blend(0, 0, 1, t) == 0 && Blend(t.residualPx * 2, 0, 1, t) == 1 &&
              Blend(0, t.motionPx * 2, t.depthRatio * 2, t) == 1 && Blend(0, t.motionPx * 2, 1, t) == 0 &&
              Blend(99, 99, 99, off) == 0,
          "the suppression: unsettled, or uncovered and farther; off: never");
}

// A still world's vectors from the poses, point by point, and what HeadVector says.
Pose Look(float yaw, float pitch, float x, float y, float z) {
    const float cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
    return {{cy * sp, sy * cp, -sy * sp, cy * cp}, {x, y, z}};
}
Vec2 Projected(const Pose& now, const Pose& before, const float (&tan)[4], const float (&prevTan)[4], float w, float h,
               float x, float y, float metres) {
    float n[9], b[9];
    PoseMatrix(now, n);
    PoseMatrix(before, b);
    const float far_ = std::min(metres, 1e7f);
    const float d[3] = {(tan[0] + x / w * (tan[1] - tan[0])) * far_, (tan[2] - y / h * (tan[2] - tan[3])) * far_, -far_};
    float world[3], v[3];
    for (int r = 0; r < 3; ++r) world[r] = n[r * 3] * d[0] + n[r * 3 + 1] * d[1] + n[r * 3 + 2] * d[2] + now.p[r];
    for (int r = 0; r < 3; ++r) {
        v[r] = 0;
        for (int c = 0; c < 3; ++c) v[r] += b[c * 3 + r] * (world[c] - before.p[c]);
    }
    return {(v[0] / -v[2] - prevTan[0]) / (prevTan[1] - prevTan[0]) * w - x,
            (prevTan[2] - v[1] / -v[2]) / (prevTan[2] - prevTan[3]) * h - y};
}

// The largest distance of a pixel's content from where it belongs (`from`: its place in the image given), over the
// pixels `in` says.
float Worst(const std::vector<Pixel>& out, uint32_t w, const std::function<Vec2(float, float)>& from,
            const std::function<bool(float, float)>& in) {
    float worst = out.empty() ? 1e9f : 0;
    for (size_t i = 0; i < out.size(); ++i) {
        const float x = (float)(i % w) + 0.5f, y = (float)(i / w) + 0.5f;
        if (!in(x, y)) continue;
        const Vec2 f = from(x, y);
        worst = std::max(worst, std::hypot(out[i].r - f.x, out[i].g - f.y));
    }
    return worst;
}
Vec2 Same(float x, float y) { return {x, y}; }
bool Everywhere(float, float) { return true; }

// The head turns and moves over a still world: the vectors hold nothing but that, so nothing may move.
void HeadMotion() {
    printf(" the head's motion\n");
    const Pose before = Look(0.10f, -0.05f, 0.02f, 1.20f, 0.30f), now = Look(0.13f, -0.04f, 0.03f, 1.205f, 0.28f);
    const float jitter[2] = {0.3f, -0.4f};
    const uint32_t w = 80, h = 60;
    auto metres = [](float x, float y) { return y > 40 ? 0.7f : y < 10 ? 1e30f : 8 + 0.2f * x; };  // cockpit, sky, world
    auto motion = [&](float x, float y, float z) { return Projected(now, before, kTan, kTan, w, h, x, y, z); };
    const ViewData v = MakeView(w, h, kTan, kTan, jitter, motion, metres);
    const Head head = HeadOf(now, before);
    float worst = 0, longest = 0;
    for (float y = 0.5f; y < h; y += 5)
        for (float x = 0.5f; x < w; x += 5) {
            const Vec2 a = motion(x, y, metres(x, y)), b = HeadVector(head, kTan, kTan, w, h, x, y, metres(x, y));
            worst = std::max(worst, std::hypot(a.x - b.x, a.y - b.y));
            longest = std::max(longest, std::hypot(a.x, a.y));
        }
    Check(longest > 1 && worst < 0.01f, "the head's vector of a still point is the one projected from the poses");
    EyeSource e = MakeEye(160, 120, kTan, Places(160, 120), v);
    e.pose = now;
    e.before = before;
    Check(Worst(DrawEye(0, e, 0.5f), 160, Same, Everywhere) < 0.05f, "a still world: every pixel stays");
    e.outer.headInVectors = false;
    Check(Worst(DrawEye(0, e, 0.5f), 160, Same, Everywhere) > 0.5f, "... and moves when the head is left in");
}

// The eye moves on after the frame: every point of a still world by what its distance makes of it.
void Drift() {
    printf(" the eye's own move\n");
    const uint32_t w = 160, h = 120;
    auto still = [](float, float, float) { return Vec2{}; };
    const float drift[3] = {0.004f, -0.003f, -0.006f};
    for (const float metres : {0.7f, 40.0f}) {
        const ViewData v = MakeView(80, 60, kTan, kTan, kNoJitter, still, [=](float, float) { return metres; });
        EyeSource e = MakeEye(w, h, kTan, Places(w, h), v);
        memcpy(e.drift, drift, sizeof(drift));
        float longest = 0;
        auto from = [&](float x, float y) {  // the tangent it came from: the point less the eye's move, turned round
            const float k = 1 + drift[2] / metres;
            const float tx = (kTan[0] + x / w * (kTan[1] - kTan[0])) * k + drift[0] / metres;
            const float ty = (kTan[2] - y / h * (kTan[2] - kTan[3])) * k + drift[1] / metres;
            const Vec2 p{(tx - kTan[0]) / (kTan[1] - kTan[0]) * w, (kTan[2] - ty) / (kTan[2] - kTan[3]) * h};
            longest = std::max(longest, std::hypot(p.x - x, p.y - y));
            return p;
        };
        const float worst = Worst(DrawEye(0, e, 0.5f), w, from, [&](float x, float y) {
            return x > 3 && x < w - 3 && y > 3 && y < h - 3;
        });
        printf("       at %.1f m: up to %.2f px, off by %.3f\n", metres, longest, worst);
        Check(worst < 0.05f && (metres < 1 ? longest > 0.5f : longest < 0.05f),
              metres < 1 ? "the cockpit stands where the moved eye sees it" : "... and the road hardly moves");
        e.drift[0] = e.drift[1] = e.drift[2] = 0;
        Check(Worst(DrawEye(0, e, 0.5f), w, Same, Everywhere) == 0, "... without it everything stays");
    }
}

// Bilinear from a map of the CPU's, clamped at its edges.
Vec2 Bilinear(const std::vector<Vec2>& map, uint32_t w, uint32_t h, float tx, float ty) {
    const float bx = tx - 0.5f, by = ty - 0.5f, fx = bx - std::floor(bx), fy = by - std::floor(by);
    auto at = [&](int x, int y) {
        return map[(size_t)std::clamp(y, 0, (int)h - 1) * w + std::clamp(x, 0, (int)w - 1)];
    };
    const int x = (int)std::floor(bx), y = (int)std::floor(by);
    const Vec2 a = at(x, y), b = at(x + 1, y), c = at(x, y + 1), d = at(x + 1, y + 1);
    auto mix = [&](float p, float q, float r, float s) {
        const float top = p + (q - p) * fx, low = r + (s - r) * fx;
        return top + (low - top) * fy;
    };
    return {mix(a.x, b.x, c.x, d.x), mix(a.y, b.y, c.y, d.y)};
}

void AgainstCpu() {
    printf(" the shader against the math\n");
    const uint32_t w = 192, h = 128, vw = 96, vh = 80;
    const float jitter[2] = {0.25f, -0.125f}, fraction = 0.42f;
    auto motion = [](float x, float y, float) {
        return Vec2{-7 + 3 * std::sin(x / 14), 4 + 2.5f * std::cos(y / 11 + x / 30)};
    };
    const ViewData v = MakeView(vw, vh, kTan, kTan, jitter, motion, [](float, float) { return 12.0f; });
    const EyeSource e = MakeEye(w, h, kTan, Places(w, h), v);
    const std::vector<Pixel> out = DrawEye(0, e, fraction);

    Geometry g;
    memcpy(g.outTan, kTan, sizeof(kTan));
    memcpy(g.viewTan, kTan, sizeof(kTan));
    g.outW = w, g.outH = h, g.viewW = vw, g.viewH = vh;
    const Vec2 scale = VectorScale(g);
    std::vector<Vec2> map;
    for (const Vec2& m : v.v) map.push_back(Push({m.x * scale.x, m.y * scale.y}, fraction, w * kMotionLimit));
    auto push = [&](Vec2 q) {
        const Vec2 uv = ViewUv(g, q.x, q.y);
        if (uv.x < 0 || uv.x > 1 || uv.y < 0 || uv.y > 1) return Vec2{};
        return Bilinear(map, vw, vh, uv.x * vw + jitter[0], uv.y * vh + jitter[1]);
    };
    auto inside = [&](Vec2 p) { return Vec2{std::clamp(p.x, 0.5f, w - 0.5f), std::clamp(p.y, 0.5f, h - 0.5f)}; };
    float longest = 0;
    auto from = [&](float x, float y) {
        const Sample s = Gather({x, y}, push, [](Vec2) { return 12.0f; }, ThresholdsOf(kSuppression));
        const Vec2 p = inside(s.from);
        longest = std::max(longest, std::hypot(p.x - x, p.y - y));
        return Vec2{p.x + (x - p.x) * s.blend, p.y + (y - p.y) * s.blend};
    };
    // A search that ends on the image's very edge: rounding decides whether it is inside, where the push stops.
    auto decided = [&](float x, float y) {
        const Vec2 p = Gather({x, y}, push, [](Vec2) { return 12.0f; }, ThresholdsOf(kSuppression)).from;
        const float edge = std::min({std::fabs(p.x), std::fabs(p.y), std::fabs(p.x - w), std::fabs(p.y - h)});
        return edge > 0.01f;
    };
    int ties = 0;
    for (size_t i = 0; i < out.size(); ++i) ties += !decided((float)(i % w) + 0.5f, (float)(i / w) + 0.5f);
    Check(ties < 10, "only a few searches end on the image's very edge (left out)");
    const float worst = Worst(out, w, from, decided);
    printf("       pushes up to %.2f px, the sources apart by %.4f px at most\n", longest, worst);
    Check(longest > 5 && worst < 0.08f, "every pixel comes from where the CPU says");
}

// A textured box 5 m away drives right over a still background at 60 m.
void Box() {
    printf(" a moving box\n");
    const uint32_t w = 200, h = 100;
    auto inBox = [](float x, float y) { return x > 60 && x < 120 && y > 30 && y < 70; };
    const ViewData v = MakeView(
        w, h, kTan, kTan, kNoJitter, [&](float x, float y, float) { return inBox(x, y) ? Vec2{-12, 0} : Vec2{}; },
        [&](float x, float y) { return inBox(x, y) ? 5.0f : 60.0f; });
    std::vector<Pixel> image = Places(w, h);
    for (Pixel& p : image) p.b = inBox(p.r, p.g) ? 1.0f : 0.0f;
    const EyeSource e = MakeEye(w, h, kTan, image, v);
    const std::vector<Pixel> out = DrawEye(0, e, 0.5f);
    Check(Worst(out, w, [](float x, float y) { return Vec2{x - 6, y}; },
                [](float x, float y) { return x > 70 && x < 118 && y > 33 && y < 67; }) < 0.05f,
          "the box's content stands 6 pixels on");
    Check(Worst(out, w, Same, [&](float x, float y) { return x < 57 || x > 130 || y < 27 || y > 73; }) < 0.01f,
          "the background stays");
    auto blueAt = [&](uint32_t x) { return out.empty() ? -1.0f : out[50 * w + x].b; };
    Check(blueAt(118) == 1 && blueAt(128) == 0, "nothing of it past its new front edge");
    int front = 0, rear = 0;
    for (uint32_t x = 121; x < 125; ++x) front += blueAt(x) > 0.9f;
    for (uint32_t x = 61; x < 65; ++x) rear += blueAt(x) < 0.1f;
    printf("       its outline: %d of 4 pixels covered in front, %d of 4 uncovered behind\n", front, rear);
    Check(front == 4, "its front covers the background it drove over");
    Check(rear == 4, "behind it the background, not the box at its old place");
}

// The same in views of fewer pixels than the eye, where a texel covers several: both directions and up, over a
// background that moves too, beside a still post in front of everything.
void Outlines() {
    printf(" outlines in views of another size\n");
    const uint32_t w = 240, h = 160;
    struct Case {
        uint32_t vw, vh;
        Vec2 box, back;  // pushes over the vectors' span in the eye's pixels
        const char* name;
    };
    for (const Case& k : {Case{240, 160, {24, 0}, {0, 0}, "to the right, a texel per pixel"},
                          Case{80, 53, {-24, 0}, {0, 0}, "to the left, three pixels per texel"},
                          Case{120, 80, {0, -20}, {0, 0}, "up, two pixels per texel"},
                          Case{120, 80, {-30, 0}, {-10, 0}, "over a background that moves the same way"},
                          Case{120, 80, {10, 0}, {-16, 0}, "against the background"}}) {
        auto inBox = [](float x, float y) { return x > 90 && x < 150 && y > 50 && y < 110; };
        const float sx = (float)w / k.vw, sy = (float)h / k.vh;
        const ViewData v = MakeView(
            k.vw, k.vh, kTan, kTan, kNoJitter,
            [&](float x, float y, float) {
                const Vec2 p = inBox(x * sx, y * sy) ? k.box : k.back;
                return Vec2{-p.x / sx, -p.y / sy};
            },
            [&](float x, float y) { return inBox(x * sx, y * sy) ? 5.0f : 60.0f; });
        std::vector<Pixel> image = Places(w, h);
        for (Pixel& p : image) p.b = inBox(p.r, p.g) ? 1.0f : 0.0f;
        const std::vector<Pixel> out = DrawEye(0, MakeEye(w, h, kTan, image, v), 0.5f);
        int wrong = 0, all = 0;
        const float margin = std::max(sx, sy) + 1;  // an edge is known to a texel
        for (uint32_t y = 30; y < h - 30; ++y)
            for (uint32_t x = 40; x < w - 40; ++x) {
                const float bx = x + 0.5f - k.box.x / 2, by = y + 0.5f - k.box.y / 2;
                const float d = std::max(std::max(90 - bx, bx - 150), std::max(50 - by, by - 110));
                if (std::fabs(d) < margin) continue;
                ++all;
                wrong += out.empty() || std::fabs(out[y * w + x].b - (d < 0 ? 1.0f : 0.0f)) > 0.1f;
            }
        char what[160];
        snprintf(what, sizeof(what), "%s: the whole box stands where it drove (%d of %d pixels wrong)", k.name, wrong, all);
        Check(wrong == 0, what);
    }
}

// A thin slanted pole in the focus window, where outer's texels are far coarser than it: what it uncovers has to be told
// by focus's depth. `density`: focus's texels per eye pixel; above 1 its maps are made at the eye's.
void Pole(int density) {
    printf(" a pole in the focus window, %d texel(s) of it per pixel\n", density);
    const uint32_t w = 320, h = 240;
    const float window[4] = {kTan[0] + (kTan[1] - kTan[0]) * 0.2f, kTan[0] + (kTan[1] - kTan[0]) * 0.8f,
                             kTan[2] - (kTan[2] - kTan[3]) * 0.2f, kTan[2] - (kTan[2] - kTan[3]) * 0.8f};
    const float drive = 14;  // pixels over the vectors' span
    auto inPole = [](float x, float y) { return std::fabs(x - 150 - y * 0.3f) < 4; };
    auto view = [&](uint32_t vw, uint32_t vh, const float(&tan)[4]) {
        const float kx = (tan[1] - tan[0]) / (kTan[1] - kTan[0]) * w / vw, x0 = (tan[0] - kTan[0]) / (kTan[1] - kTan[0]) * w;
        const float ky = (tan[2] - tan[3]) / (kTan[2] - kTan[3]) * h / vh, y0 = (kTan[2] - tan[2]) / (kTan[2] - kTan[3]) * h;
        return MakeView(
            vw, vh, tan, tan, kNoJitter,
            [=](float x, float y, float) { return inPole(x0 + x * kx, y0 + y * ky) ? Vec2{-drive / kx, 0} : Vec2{}; },
            [=](float x, float y) { return inPole(x0 + x * kx, y0 + y * ky) ? 30.0f : 1e30f; });
    };
    std::vector<Pixel> image = Places(w, h);
    for (Pixel& p : image) p.b = inPole(p.r, p.g) ? 1.0f : 0.0f;
    const ViewData outer = view(40, 30, kTan), focus = view(192 * density, 144 * density, window);
    EyeSource e = MakeEye(w, h, kTan, image, outer);
    e.focus = focus.src;
    e.hasFocus = true;
    const uint64_t reduced = GetStats().focusReduced;
    const std::vector<Pixel> out = DrawEye(0, e, 0.5f);
    Check((GetStats().focusReduced > reduced) == (density > 1), "focus read at the eye's density where it is denser");
    int left = 0, missing = 0;
    for (uint32_t y = 60; y < 180; ++y)
        for (uint32_t x = 80; x < 240; ++x) {
            const float d = std::fabs(x + 0.5f - drive / 2 - 150 - (y + 0.5f) * 0.3f);
            const float b = out.empty() ? -1 : out[y * w + x].b;
            left += d > 6 && b > 0.1f;
            missing += d < 2 && b < 0.9f;
        }
    printf("       %d pixels of it left behind, %d missing where it stands\n", left, missing);
    Check(left == 0 && missing == 0, "a thin pole leaves nothing behind");
}

// The window follows the gaze: its vectors hold the window's move; with that taken out nothing moves. Then a car in the
// window, which only focus's vectors know.
void Window() {
    printf(" the focus window\n");
    const uint32_t w = 240, h = 160, fw = 120, fh = 90;
    const Pose before = Look(0.02f, 0.01f, 0, 1.2f, 0), now = Look(0.03f, 0.005f, 0.004f, 1.2f, -0.01f);
    const float was[4] = {-0.45f, 0.35f, 0.50f, -0.20f}, is[4] = {-0.35f, 0.45f, 0.42f, -0.28f}, jitter[2] = {-0.2f, 0.4f};
    auto metres = [](float, float) { return 20.0f; };
    auto still = [&](const float(&tan)[4], const float(&prev)[4], float vw, float vh) {
        return [=, &tan, &prev](float x, float y, float z) { return Projected(now, before, tan, prev, vw, vh, x, y, z); };
    };
    const ViewData outer = MakeView(80, 54, kTan, kTan, jitter, still(kTan, kTan, 80, 54), metres);
    const ViewData focus = MakeView(fw, fh, is, was, jitter, still(is, was, fw, fh), metres);
    EyeSource e = MakeEye(w, h, kTan, Places(w, h), outer);
    e.focus = focus.src;
    e.hasFocus = true;
    e.feather = 0.2f;
    e.pose = now;
    e.before = before;
    Check(Worst(DrawEye(1, e, 0.5f), w, Same, Everywhere) < 0.05f, "the window moved, the world still: every pixel stays");

    const float perX = fw / (is[1] - is[0]) * (kTan[1] - kTan[0]) / w;  // window pixels per eye pixel
    auto driving = [&](float x, float y, float z) {
        const Vec2 f = still(is, was, fw, fh)(x, y, z);
        return Vec2{f.x - 10 * perX, f.y};
    };
    e.focus = MakeView(fw, fh, is, was, jitter, driving, metres).src;
    auto place = [&](float x, float y) {  // in the window, 0..1
        const float tx = kTan[0] + x / w * (kTan[1] - kTan[0]), ty = kTan[2] - y / h * (kTan[2] - kTan[3]);
        return Vec2{(tx - is[0]) / (is[1] - is[0]), (is[2] - ty) / (is[2] - is[3])};
    };
    const std::vector<Pixel> out = DrawEye(1, e, 0.5f);
    Check(Worst(out, w, [](float x, float y) { return Vec2{x - 5, y}; },
                [&](float x, float y) {
                    const Vec2 p = place(x - 5, y), q = place(x, y);
                    return p.x > 0.21f && q.x < 0.79f && q.y > 0.21f && q.y < 0.79f;
                }) < 0.08f,
          "inside the window the pixels go by focus's own vectors");
    Check(Worst(out, w, Same, [&](float x, float y) {
              const Vec2 q = place(x, y);
              return q.x < -0.06f || q.x > 1.06f || q.y < -0.02f || q.y > 1.02f;
          }) < 0.05f,
          "outside it by outer's");
    e.hasFocus = false;
    Check(Worst(DrawEye(1, e, 0.5f), w, Same, Everywhere) < 0.05f, "without focus's vectors by outer's everywhere");
}

// A shadow that keeps its place while the road's vectors move on.
void Shadow() {
    printf(" what does not follow its vector\n");
    const uint32_t w = 160, h = 100;
    const ViewData v = MakeView(w, h, kTan, kTan, kNoJitter, [](float, float, float) { return Vec2{-16, 0}; },
                                [](float, float) { return 15.0f; });
    std::vector<Pixel> image;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const float l = x >= 60 && x < 100 && y >= 30 && y < 70 ? 0.1f : 0.6f;
            image.push_back({l, l, l, 1});
        }
    EyeSource e = MakeEye(w, h, kTan, image, v);
    e.time = 1000;
    const Stats s0 = GetStats();
    std::vector<Pixel> out = DrawEye(0, e, 0.5f);
    auto at = [&](uint32_t x) { return out.empty() ? -1.0f : out[50 * w + x].r; };
    Check(std::fabs(at(63) - 0.6f) < 0.01f && std::fabs(at(104) - 0.1f) < 0.01f && GetStats().checked == s0.checked,
          "the first frame: the shadow goes with the road");
    e.time = 2000;
    e.beforeTime = 1000;
    out = DrawEye(0, e, 0.5f);
    Check(std::fabs(at(63) - 0.1f) < 0.01f && std::fabs(at(104) - 0.6f) < 0.01f && GetStats().checked == s0.checked + 1,
          "seen at the same place in the frame before: it stays");
    e.time = 4000;
    e.beforeTime = 3000;
    out = DrawEye(0, e, 0.5f);
    Check(std::fabs(at(104) - 0.1f) < 0.01f, "a frame before that was not kept: no comparison");
}

// The swapchain's way: a typeless 8-bit image through sRGB views; other sizes; bad inputs; state; release.
// Content the game gives no vectors for: a pattern that moves under vectors that say it is the still sky, and a still
// half beside it. On the system's graphics card, where it has an optical flow unit.
void Flow() {
    printf(" the optical flow\n");
    const ComPtr<ID3D11Device> warpDevice = g_dev;
    const ComPtr<ID3D11DeviceContext> warpContext = g_ctx;
    Release();
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                 g_dev.ReleaseAndGetAddressOf(), nullptr, g_ctx.ReleaseAndGetAddressOf()))) {
        printf("       no graphics card: left out\n");
    } else {
        const uint32_t w = 768, h = 512;
        const int step = 24;
        auto blob = [](int x, int y) {  // soft blobs without a period
            auto at = [](int i, int j) {
                uint32_t n = (uint32_t)i * 374761393u + (uint32_t)j * 668265263u;
                n = (n ^ n >> 13) * 1274126177u;
                return 0.1f + 0.8f * (float)((n ^ n >> 16) & 255) / 255;
            };
            const int i = x / 16, j = y / 16;
            const float u = (float)(x % 16) / 16, v = (float)(y % 16) / 16;
            return (at(i, j) * (1 - u) + at(i + 1, j) * u) * (1 - v) + (at(i, j + 1) * (1 - u) + at(i + 1, j + 1) * u) * v;
        };
        auto image = [&](int moved) {
            std::vector<Pixel> px;
            for (int y = 0; y < (int)h; ++y)
                for (int x = 0; x < (int)w; ++x) {
                    const float v = blob(y < (int)h / 2 ? x + 4096 - moved : x, y);
                    px.push_back({v, v, v, 1});
                }
            return px;
        };
        const ViewData still = MakeView(192, 128, kTan, kTan, kNoJitter, [](float, float, float) { return Vec2{}; },
                                        [](float, float) { return 1e30f; });
        auto run = [&](bool flow) {
            UseFlow(flow);
            EyeSource a = MakeEye(w, h, kTan, image(0), still), b = MakeEye(w, h, kTan, image(step), still);
            a.time = flow ? 3000 : 1000;
            b.beforeTime = a.time;
            b.time = a.time + 1000;
            DrawEye(0, a, 0.5f);
            return DrawEye(0, b, 0.5f);
        };
        auto off = [&](const std::vector<Pixel>& out, int moved, int top) {  // the mean difference, away from the edges
            const std::vector<Pixel> want = image(moved);
            float sum = 0;
            int n = 0;
            for (uint32_t y = top + 48; y < top + h / 2 - 48; ++y)
                for (uint32_t x = 64; x < w - 64; ++x, ++n) sum += std::fabs(out[y * w + x].r - want[y * w + x].r);
            return sum / n;
        };
        const std::vector<Pixel> without = run(false);
        const uint64_t before = GetStats().withFlow;
        const std::vector<Pixel> with = run(true);
        if (GetStats().withFlow == before) {
            printf("       none on this graphics card: left out\n");
        } else if (with.empty() || without.empty()) {
            Check(false, "drawn");
        } else {
            printf("       off the pattern half a step on: %.3f without, %.3f with; the still half %.3f\n", off(without, step * 3 / 2, 0),
                   off(with, step * 3 / 2, 0), off(with, step, h / 2));
            Check(off(with, step * 3 / 2, 0) < 0.03f && off(without, step * 3 / 2, 0) > 0.1f,
                  "what moves without vectors stands half a step on with it, not without");
            Check(off(with, step, h / 2) < 0.01f, "what stands still stays");
        }
        UseFlow(false);
    }
    Release();
    g_dev = warpDevice;
    g_ctx = warpContext;
}

// A view crop: the outer view covers a part of the eye, which is black around it. Everything in the view moves the same
// way, out of it on one side and in from the black on the other.
void Cropped() {
    printf(" a view crop\n");
    const uint32_t w = 320, h = 240, x0 = 40, y0 = 24, x1 = 288, y1 = 216;
    const float perX = (kTan[1] - kTan[0]) / w, perY = (kTan[2] - kTan[3]) / h;
    const float view[4] = {kTan[0] + perX * x0, kTan[0] + perX * x1, kTan[2] - perY * y0, kTan[2] - perY * y1};
    const auto in = [&](uint32_t x, uint32_t y) { return x >= x0 && x < x1 && y >= y0 && y < y1; };
    std::vector<Pixel> image(w * h);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) image[y * w + x] = in(x, y) ? Pixel{0.5f, 0.5f, 0.5f, 1} : Pixel{0, 0, 0, 1};
    for (const float move : {9.0f, -9.0f}) {
        auto shift = [move](float, float, float) { return Vec2{move, move / 2}; };
        auto ten = [](float, float) { return 10.0f; };
        const EyeSource e = MakeEye(w, h, kTan, image, MakeView(124, 96, view, view, kNoJitter, shift, ten));
        const std::vector<Pixel> out = DrawEye(0, e, 0.5f);
        int dark = 0, lit = 0;
        for (uint32_t y = 0; y < h && !out.empty(); ++y)
            for (uint32_t x = 0; x < w; ++x) {
                const float r = out[y * w + x].r;
                if (in(x, y)) dark += r < 0.49f;
                else lit += r > 0.001f;
            }
        printf("       moving %+.0f: %d pixels of the view darkened, %d of the black lit\n", move, dark, lit);
        Check(!out.empty() && !dark && !lit, "the black around the view stays out of it, and the view out of the black");
    }
}

void Resources() {
    printf(" resources\n");
    std::vector<uint32_t> px(64 * 48);
    for (size_t i = 0; i < px.size(); ++i) px[i] = 0xFF000000u | (uint32_t)(i * 2654435761u >> 8);
    auto nothing = [](float, float, float) { return Vec2{}; };
    auto ten = [](float, float) { return 10.0f; };
    EyeSource e = MakeEye(64, 48, kTan, Places(64, 48), MakeView(32, 24, kTan, kTan, kNoJitter, nothing, ten));
    e.colour = Texture(64, 48, DXGI_FORMAT_R8G8B8A8_TYPELESS, px.data(), 4);
    ComPtr<ID3D11Texture2D> target = Texture(64, 48, DXGI_FORMAT_R8G8B8A8_TYPELESS, nullptr, 4);
    const DXGI_FORMAT srgb = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;

    // The game's state around it.
    ComPtr<ID3D11Texture2D> rt = Texture(16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, 4);
    ComPtr<ID3D11RenderTargetView> rtv, rtvAfter;
    ComPtr<ID3D11ShaderResourceView> srvAfter;
    g_dev->CreateRenderTargetView(rt.Get(), nullptr, &rtv);
    const D3D11_VIEWPORT vp{1, 2, 3, 4, 0, 1};
    g_ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
    g_ctx->PSSetShaderResources(3, 1, e.outer.depth.GetAddressOf());
    const bool drawn = Draw(g_ctx.Get(), 0, e, target.Get(), srgb, 0.5f);
    D3D11_VIEWPORT vpAfter{};
    UINT n = 1;
    D3D11_PRIMITIVE_TOPOLOGY topology{};
    ComPtr<ID3D11PixelShader> ps;
    g_ctx->OMGetRenderTargets(1, &rtvAfter, nullptr);
    g_ctx->RSGetViewports(&n, &vpAfter);
    g_ctx->IAGetPrimitiveTopology(&topology);
    g_ctx->PSGetShaderResources(3, 1, &srvAfter);
    g_ctx->PSGetShader(&ps, nullptr, nullptr);
    Check(drawn && rtvAfter == rtv && !memcmp(&vp, &vpAfter, sizeof(vp)) && topology == D3D11_PRIMITIVE_TOPOLOGY_LINELIST &&
              srvAfter == e.outer.depth && !ps,
          "the game's pipeline state is left as it was");
    Check(Read<uint32_t>(target.Get()) == px, "a still eye through the sRGB format: bit for bit");

    const uint64_t bytes = GetStats().bytes;
    EyeSource big = MakeEye(128, 96, kTan, Places(128, 96), MakeView(64, 48, kTan, kTan, kNoJitter, nothing, ten));
    Check(Worst(DrawEye(0, big, 0.5f), 128, Same, Everywhere) < 0.01f && GetStats().bytes > bytes, "another size");
    DrawEye(0, e, 0.5f);
    Check(Draw(g_ctx.Get(), 0, e, target.Get(), srgb, 0.5f) && GetStats().bytes == bytes,
          "back to the first one: as much memory as before");

    EyeSource bad = e;
    bad.outer.motion.Reset();
    const bool noVectors = Draw(g_ctx.Get(), 0, bad, target.Get(), srgb, 0.5f);
    bad = e;
    bad.outer.tan[1] = bad.outer.tan[0];
    const bool noView = Draw(g_ctx.Get(), 0, bad, target.Get(), srgb, 0.5f);
    const bool badFormat = Draw(g_ctx.Get(), 0, e, target.Get(), DXGI_FORMAT_R32G32_FLOAT, 0.5f);
    Check(!noVectors && !noView && !badFormat && Draw(g_ctx.Get(), 0, e, target.Get(), srgb, 0.5f),
          "no vectors, no field of view, a format that does not fit: not drawn, the next one is");

    Release();
    Check(GetStats().bytes == 0, "released: no textures left in the counter");
    g_ctx->ClearState();
}

}  // namespace

int RunFramegenWarp() {
    printf("Frame generation's warp (framegen_warp.h)\n");
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g_dev, nullptr,
                                 &g_ctx))) {
        printf("No WARP device\n");
        return 1;
    }
    SetLog([](const char* line) { printf("       log: %s\n", line); });
    ComPtr<ID3D11DeviceContext> c = g_ctx;
    auto refs = [&] {
        g_ctx->Flush();
        g_dev->AddRef();
        return g_dev->Release();
    };
    const ULONG before = refs();
    Math();
    HeadMotion();
    Drift();
    AgainstCpu();
    Box();
    Outlines();
    Pole(1);
    Pole(2);
    Window();
    Shadow();
    Flow();
    Cropped();
    Resources();
    Release();
    const ULONG after = refs();
    printf("       device references: %lu before, %lu after\n", before, after);
    Check(after == before, "nothing of the module's is left on the device");
    c.Reset();
    g_ctx.Reset();
    g_dev.Reset();
    printf(g_bad ? "FAILED: %d\n" : "OK\n", g_bad);
    return g_bad ? 1 : 0;
}
