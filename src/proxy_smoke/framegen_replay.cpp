// --framegen-replay <file.fgc> [out folder]: the frames of a capture ([debug] framegen_capture_key, framegen_capture.h)
// through frame generation's warp again, outside the game.
// - Each frame moved on by its whole span against the next frame the game drew (that one turned back to the frame's head
//   pose): the mean difference and the share of pixels far off, with the frame repeated as it is for comparison. A
//   generated frame goes half that way, so these are upper bounds; they tell one version of the warp from another.
// - BMP files: the frame, the frame generated after it, the one moved on by the whole span, the next one, the difference.
// --framegen-bench [focus multiplier] [out folder]: the warp's GPU time at the size of a game's eyes, on made-up input (no
// file needed); with a folder the focus window of the frame and of the generated one.
#include <windows.h>

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "../proxy/framegen_capture.h"
#include "../proxy/framegen_warp.h"

namespace {

using Microsoft::WRL::ComPtr;
using namespace qvfr;

ComPtr<ID3D11Device> g_dev;
ComPtr<ID3D11DeviceContext> g_ctx;

bool Device() {
    for (const D3D_DRIVER_TYPE type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP})
        if (SUCCEEDED(D3D11CreateDevice(nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g_dev, nullptr, &g_ctx))) {
            fgwarp::SetLog([](const char* line) { printf("  log: %s\n", line); });
            fgwarp::UseFlow(!GetEnvironmentVariableA("QVFR_NO_FLOW", nullptr, 0));
            fgwarp::UseSharp(!GetEnvironmentVariableA("QVFR_NO_SHARP", nullptr, 0));
            return true;
        }
    printf("No Direct3D 11 device\n");
    return false;
}

ComPtr<ID3D11Texture2D> Texture(UINT w, UINT h, DXGI_FORMAT format, const void* texels = nullptr) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    const D3D11_SUBRESOURCE_DATA init{texels, w * 4, 0};
    ComPtr<ID3D11Texture2D> t;
    g_dev->CreateTexture2D(&d, texels ? &init : nullptr, &t);
    return t;
}
ComPtr<ID3D11ShaderResourceView> View(ID3D11Texture2D* t) {
    ComPtr<ID3D11ShaderResourceView> s;
    g_dev->CreateShaderResourceView(t, nullptr, &s);
    return s;
}

using Image = std::vector<uint32_t>;  // a crop, RGBA

struct Frame {
    fgcapture::Header h;
    Image colour, inserted;
    std::vector<uint32_t> motion[2], depth[2];  // outer, focus
};

bool Load(const char* path, std::vector<Frame>& frames) {
    std::ifstream f(path, std::ios::binary);
    char magic[8];
    uint32_t n[2] = {};
    if (!f.read(magic, 8) || memcmp(magic, fgcapture::kMagic, 8) || !f.read((char*)n, 8) ||
        n[1] != sizeof(fgcapture::Header))
        return false;
    for (uint32_t i = 0; i < n[0]; ++i) {
        Frame x;
        f.read((char*)&x.h, sizeof(x.h));
        auto block = [&](std::vector<uint32_t>& to, uint32_t w, uint32_t h) {
            to.resize((size_t)w * h);
            f.read((char*)to.data(), to.size() * 4);
        };
        block(x.colour, x.h.cw, x.h.ch);
        if (x.h.inserted) block(x.inserted, x.h.cw, x.h.ch);
        for (int v = 0; v < (x.h.hasFocus ? 2 : 1); ++v) {
            const fgcapture::ViewHeader& h = v ? x.h.focus : x.h.outer;
            block(x.motion[v], h.w, h.h);
            block(x.depth[v], h.w, h.h);
        }
        if (!f) return false;
        frames.push_back(std::move(x));
    }
    return true;
}

fgwarp::ViewSource ViewOf(const fgcapture::ViewHeader& h, const std::vector<uint32_t>& motion,
                          const std::vector<uint32_t>& depth) {
    fgwarp::ViewSource v;
    v.motion = View(Texture(h.w, h.h, DXGI_FORMAT_R16G16_FLOAT, motion.data()).Get());
    v.depth = View(Texture(h.w, h.h, DXGI_FORMAT_R32_FLOAT, depth.data()).Get());
    v.w = h.w;
    v.h = h.h;
    memcpy(v.depthTerms, h.depthTerms, sizeof(v.depthTerms));
    memcpy(v.jitter, h.jitter, sizeof(v.jitter));
    memcpy(v.tan, h.tan, sizeof(v.tan));
    memcpy(v.prevTan, h.prevTan, sizeof(v.prevTan));
    v.headInVectors = h.headInVectors != 0;
    return v;
}

struct Replay {
    ComPtr<ID3D11Texture2D> colour, target, staging;
    fgwarp::EyeSource Source(const Frame& f) {
        const fgcapture::Header& h = f.h;
        if (!colour) {
            colour = Texture(h.w, h.h, DXGI_FORMAT_R8G8B8A8_TYPELESS);
            target = Texture(h.w, h.h, DXGI_FORMAT_R8G8B8A8_TYPELESS);
        }
        const D3D11_BOX box{h.x, h.y, 0, h.x + h.cw, h.y + h.ch, 1};
        g_ctx->UpdateSubresource(colour.Get(), 0, &box, f.colour.data(), h.cw * 4, 0);
        fgwarp::EyeSource s;
        s.colour = colour;
        s.w = h.w;
        s.h = h.h;
        memcpy(s.tan, h.tan, sizeof(s.tan));
        s.feather = h.feather;
        s.pose = h.pose;
        s.before = h.before;
        s.time = h.time;
        s.beforeTime = h.beforeTime;
        s.outer = ViewOf(h.outer, f.motion[0], f.depth[0]);
        s.hasFocus = h.hasFocus != 0;
        if (s.hasFocus) s.focus = ViewOf(h.focus, f.motion[1], f.depth[1]);
        return s;
    }
    Image Draw(const Frame& f, const fgwarp::EyeSource& s, float fraction) {
        const fgcapture::Header& h = f.h;
        if (!fgwarp::Draw(g_ctx.Get(), 0, s, target.Get(), (DXGI_FORMAT)h.format, fraction)) return {};
        if (!staging) {
            D3D11_TEXTURE2D_DESC d{};
            target->GetDesc(&d);
            d.Width = h.cw;
            d.Height = h.ch;
            d.Usage = D3D11_USAGE_STAGING;
            d.BindFlags = 0;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            g_dev->CreateTexture2D(&d, nullptr, &staging);
        }
        const D3D11_BOX box{h.x, h.y, 0, h.x + h.cw, h.y + h.ch, 1};
        g_ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, target.Get(), 0, &box);
        D3D11_MAPPED_SUBRESOURCE m{};
        Image px((size_t)h.cw * h.ch);
        if (FAILED(g_ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return {};
        for (uint32_t y = 0; y < h.ch; ++y)
            memcpy(&px[(size_t)y * h.cw], (const char*)m.pData + (size_t)y * m.RowPitch, h.cw * 4);
        g_ctx->Unmap(staging.Get(), 0);
        return px;
    }
};

// What the warp is told at each pixel of the crop, by the view it reads there: the push over the whole span without the
// head's motion (red right, green down, half is still, 64 pixels of the eye to either end) and the distance (log, white
// near, black the sky).
void Told(const Frame& f, Image& push, Image& distance) {
    const fgcapture::Header& h = f.h;
    const fgwarp::Head head = fgwarp::HeadOf(h.pose, h.before);
    push.assign((size_t)h.cw * h.ch, 0xFF000000u);
    distance = push;
    auto half = [](uint32_t v) {
        const int e = v >> 10 & 31;
        const float m = (float)(v & 1023);
        return (v & 0x8000 ? -1.0f : 1.0f) * (e ? std::ldexp(1024 + m, e - 25) : std::ldexp(m, -24));
    };
    for (uint32_t y = 0; y < h.ch; ++y)
        for (uint32_t x = 0; x < h.cw; ++x) {
            const float ex = h.x + x + 0.5f, ey = h.y + y + 0.5f;
            const float tx = h.tan[0] + ex / h.w * (h.tan[1] - h.tan[0]), ty = h.tan[2] - ey / h.h * (h.tan[2] - h.tan[3]);
            int view = 0;
            float u = 0, v = 0;
            for (int k = h.hasFocus ? 1 : 0; k >= 0; --k) {
                const fgcapture::ViewHeader& w = k ? h.focus : h.outer;
                u = (tx - w.tan[0]) / (w.tan[1] - w.tan[0]);
                v = (w.tan[2] - ty) / (w.tan[2] - w.tan[3]);
                view = k;
                if (u > 0.005f && u < 0.995f && v > 0.005f && v < 0.995f) break;
            }
            const fgcapture::ViewHeader& w = view ? h.focus : h.outer;
            const float px = u * w.w, py = v * w.h;
            const size_t at = (size_t)std::clamp((int)(py + w.jitter[1]), 0, (int)w.h - 1) * w.w +
                              std::clamp((int)(px + w.jitter[0]), 0, (int)w.w - 1);
            float d = 0;
            memcpy(&d, &f.depth[view][at], 4);
            d = d > 1e-12f ? w.depthTerms[1] / d : 1e30f;
            fgwarp::Vec2 m{half(f.motion[view][at] & 0xFFFF), half(f.motion[view][at] >> 16)};
            if (w.headInVectors) {
                const fgwarp::Vec2 r = fgwarp::HeadVector(head, w.tan, w.prevTan, (float)w.w, (float)w.h, px, py, d);
                m.x -= r.x;
                m.y -= r.y;
            }
            const float kx = (w.tan[1] - w.tan[0]) / w.w * h.w / (h.tan[1] - h.tan[0]);
            const float ky = (w.tan[2] - w.tan[3]) / w.h * h.h / (h.tan[2] - h.tan[3]);
            auto level = [](float a) { return (uint32_t)std::clamp(128 + a * 2, 0.0f, 255.0f); };
            const size_t i = (size_t)y * h.cw + x;
            push[i] = 0xFF000000u | level(-m.x * kx) | level(-m.y * ky) << 8 | 128u << 16;
            distance[i] = 0xFF000000u | (uint32_t)std::clamp(255 - 18 * (std::log2(std::min(d, 1e6f)) + 2), 0.0f, 255.0f) * 0x010101u;
        }
}

float Distance(const Frame& f, float ex, float ey) {  // at a pixel of the eye, from the outer view
    const fgcapture::Header& h = f.h;
    const fgcapture::ViewHeader& v = h.outer;
    const float tx = h.tan[0] + ex / h.w * (h.tan[1] - h.tan[0]), ty = h.tan[2] - ey / h.h * (h.tan[2] - h.tan[3]);
    const int x = (int)((tx - v.tan[0]) / (v.tan[1] - v.tan[0]) * v.w + v.jitter[0]);
    const int y = (int)((v.tan[2] - ty) / (v.tan[2] - v.tan[3]) * v.h + v.jitter[1]);
    float d = 0;
    memcpy(&d, &f.depth[0][(size_t)std::clamp(y, 0, (int)v.h - 1) * v.w + std::clamp(x, 0, (int)v.w - 1)], 4);
    d -= v.depthTerms[0];
    return d > 1e-12f ? v.depthTerms[1] / d : 1e30f;
}

// `next` as it would look from `f`'s head pose; alpha 0 outside its crop.
Image Turned(const Frame& f, const Frame& next) {
    const fgcapture::Header& h = f.h;
    const fgwarp::Head head = fgwarp::HeadOf(h.pose, next.h.pose);
    Image out((size_t)h.cw * h.ch);
    for (uint32_t y = 0; y < h.ch; ++y)
        for (uint32_t x = 0; x < h.cw; ++x) {
            const float ex = h.x + x + 0.5f, ey = h.y + y + 0.5f;
            const fgwarp::Vec2 v = fgwarp::HeadVector(head, h.tan, next.h.tan, (float)h.w, (float)h.h, ex, ey, Distance(f, ex, ey));
            const float sx = x + v.x, sy = y + v.y;
            const int x0 = (int)std::floor(sx), y0 = (int)std::floor(sy);
            if (x0 < 0 || y0 < 0 || x0 + 1 >= (int)h.cw || y0 + 1 >= (int)h.ch) continue;
            const float fx = sx - x0, fy = sy - y0;
            uint32_t px = 0xFF000000u;
            for (int k = 0; k < 24; k += 8) {
                auto at = [&](int dx, int dy) { return (float)(next.colour[(size_t)(y0 + dy) * h.cw + x0 + dx] >> k & 255); };
                const float t = at(0, 0) * (1 - fx) + at(1, 0) * fx, b = at(0, 1) * (1 - fx) + at(1, 1) * fx;
                px |= (uint32_t)std::lround(t * (1 - fy) + b * fy) << k;
            }
            out[(size_t)y * h.cw + x] = px;
        }
    return out;
}

// How a rigid part of the scene moved over a frame against the head: fitted to the vectors and distances of the outer
// view's texels between two distances. Even steps from frame to frame are what makes motion look smooth.
struct Step {
    bool ok = false;
    double turn[3] = {}, move[3] = {};  // degrees (pitch, yaw, roll), metres
    double off = 0;                     // the median miss, pixels of the view
};
Step StepOf(const Frame& f, float nearM, float farM) {
    const fgcapture::ViewHeader& w = f.h.outer;
    const fgwarp::Head head = fgwarp::HeadOf(f.h.pose, f.h.before);
    auto half = [](uint32_t v) {
        const int e = v >> 10 & 31;
        const double m = (double)(v & 1023);
        return (v & 0x8000 ? -1.0 : 1.0) * (e ? std::ldexp(1024 + m, e - 25) : std::ldexp(m, -24));
    };
    struct Point {
        double x, y, inv, u, v;  // the direction (z = -1), 1 / distance, the same point's before
    };
    std::vector<Point> points;
    for (uint32_t y = 4; y + 4 < w.h; y += 5)
        for (uint32_t x = 4; x + 4 < w.w; x += 5) {
            const size_t i = (size_t)y * w.w + x;
            float d;
            memcpy(&d, &f.depth[0][i], 4);
            d = d > 1e-12f ? w.depthTerms[1] / d : 1e30f;
            if (d < nearM || d > farM) continue;
            const float px = x + 0.5f - w.jitter[0], py = y + 0.5f - w.jitter[1];
            fgwarp::Vec2 h{};
            if (w.headInVectors) h = fgwarp::HeadVector(head, w.tan, w.prevTan, (float)w.w, (float)w.h, px, py, d);
            const double sx = (w.tan[1] - w.tan[0]) / w.w, sy = (w.tan[2] - w.tan[3]) / w.h;
            points.push_back({w.tan[0] + px * sx, w.tan[2] - py * sy, 1.0 / d, (half(f.motion[0][i] & 0xFFFF) - h.x) * sx,
                              -(half(f.motion[0][i] >> 16) - h.y) * sy});
        }
    Step s;
    if (points.size() < 300) return s;
    // Small motion: u = wy + wz y + (tx + x tz) inv + x (wy x - wx y) ..., solved with weights that let outliers go.
    double q[6] = {};
    std::vector<double> off(points.size());
    double scale = 1e9;
    for (int round = 0; round < 12; ++round) {
        double a[6][7] = {};
        for (size_t n = 0; n < points.size(); ++n) {
            const Point& p = points[n];
            // before = (d + w x d) + t inv, d = (x, y, -1); projected: (bx / -bz, by / -bz).
            double ru = p.u, rv = p.v;
            const double bx = p.x + q[1] * -1 - q[2] * p.y + q[3] * p.inv, by = p.y + q[2] * p.x + q[0] + q[4] * p.inv,
                         bz = -1 + q[0] * p.y - q[1] * p.x + q[5] * p.inv;
            ru -= bx / -bz - p.x;
            rv -= by / -bz - p.y;
            off[n] = std::hypot(ru, rv);
            const double k = 1 / (1 + off[n] * off[n] / (scale * scale));
            const double gu[6] = {p.x * p.y, -1 - p.x * p.x, -p.y, p.inv, 0, p.x * p.inv};
            const double gv[6] = {1 + p.y * p.y, -p.x * p.y, p.x, 0, p.inv, p.y * p.inv};
            for (int i = 0; i < 6; ++i) {
                for (int j = 0; j < 6; ++j) a[i][j] += k * (gu[i] * gu[j] + gv[i] * gv[j]);
                a[i][6] += k * (gu[i] * ru + gv[i] * rv);
            }
        }
        for (int i = 0; i < 6; ++i) {  // Gauss-Jordan
            int best = i;
            for (int j = i + 1; j < 6; ++j)
                if (std::fabs(a[j][i]) > std::fabs(a[best][i])) best = j;
            std::swap(a[i], a[best]);
            if (std::fabs(a[i][i]) < 1e-12) return s;
            for (int j = 0; j < 6; ++j) {
                if (j == i) continue;
                const double m = a[j][i] / a[i][i];
                for (int k = i; k < 7; ++k) a[j][k] -= m * a[i][k];
            }
        }
        for (int i = 0; i < 6; ++i) q[i] += a[i][6] / a[i][i];
        std::vector<double> sorted = off;
        std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
        scale = std::max(sorted[sorted.size() / 2] * 2, 1e-6);
        s.off = sorted[sorted.size() / 2] / ((w.tan[1] - w.tan[0]) / w.w);
    }
    s.ok = true;
    for (int i = 0; i < 3; ++i) {
        s.turn[i] = q[i] * 57.29578;
        s.move[i] = q[3 + i];
    }
    return s;
}

struct Error {
    double mean = 0, far_ = 0;  // of 255; the share of pixels off by more than 32
};
Error Compare(const Image& a, const Image& truth, Image* map = nullptr) {
    Error e;
    uint64_t n = 0;
    if (map) map->assign(a.size(), 0xFF000000u);
    for (size_t i = 0; i < a.size(); ++i) {
        if (!(truth[i] >> 24)) continue;
        int worst = 0, sum = 0;
        for (int k = 0; k < 24; k += 8) {
            const int d = std::abs((int)(a[i] >> k & 255) - (int)(truth[i] >> k & 255));
            worst = std::max(worst, d);
            sum += d;
        }
        ++n;
        e.mean += sum / 3.0;
        e.far_ += worst > 32;
        if (map) (*map)[i] = 0xFF000000u | (uint32_t)std::min(255, worst * 3) * 0x010101u;
    }
    if (n) e.mean /= (double)n, e.far_ /= (double)n;
    return e;
}

// How far the moved on frame misses the next one, by tiles with detail: the shift that lines a tile up with it.
// Medians over the cockpit's tiles and the world's, with the push the warp was given there.
void Misses(const Frame& f, const Image& moved, const Image& next, const Image& push) {
    const int w = (int)f.h.cw, h = (int)f.h.ch, tile = 48, reach = 24;
    auto grey = [](const Image& m) {
        std::vector<float> g(m.size());
        for (size_t i = 0; i < m.size(); ++i)
            g[i] = 0.3f * (m[i] & 255) + 0.6f * (m[i] >> 8 & 255) + 0.1f * (m[i] >> 16 & 255);
        return g;
    };
    const std::vector<float> a = grey(moved), b = grey(next);
    struct Kind {
        const char* name;
        std::vector<float> mx, my, px, py;
    } kinds[2] = {{"cockpit"}, {"world"}};
    for (int y = reach; y + tile + reach < h; y += tile)
        for (int x = reach; x + tile + reach < w; x += tile) {
            const float d = Distance(f, f.h.x + x + tile / 2.0f, f.h.y + y + tile / 2.0f);
            Kind* k = d < 2 ? &kinds[0] : d > 5 && d < 1e4f ? &kinds[1] : nullptr;
            if (!k || !(next[(size_t)y * w + x] >> 24) || !(next[(size_t)(y + tile) * w + x + tile] >> 24)) continue;
            float gx = 0, gy = 0;
            for (int j = 0; j < tile; j += 2)
                for (int i = 0; i < tile; i += 2) {
                    const size_t at = (size_t)(y + j) * w + x + i;
                    gx += std::fabs(b[at + 1] - b[at]);
                    gy += std::fabs(b[at + w] - b[at]);
                }
            if (gx < 5 * 576 || gy < 5 * 576) continue;
            float best = 1e30f;
            int bx = 0, by = 0;
            auto cost = [&](int sx, int sy) {
                float c = 0;
                for (int j = 0; j < tile; j += 2)
                    for (int i = 0; i < tile; i += 2)
                        c += std::fabs(a[(size_t)(y + j - sy) * w + x + i - sx] - b[(size_t)(y + j) * w + x + i]);
                if (c < best) best = c, bx = sx, by = sy;
            };
            for (int sy = -reach; sy <= reach; sy += 2)
                for (int sx = -reach; sx <= reach; sx += 2) cost(sx, sy);
            const int cx = bx, cy = by;
            for (int sy = std::max(cy - 1, -reach); sy <= std::min(cy + 1, reach); ++sy)
                for (int sx = std::max(cx - 1, -reach); sx <= std::min(cx + 1, reach); ++sx) cost(sx, sy);
            k->mx.push_back((float)bx);
            k->my.push_back((float)by);
            const uint32_t p = push[(size_t)(y + tile / 2) * w + x + tile / 2];
            k->px.push_back(((float)(p & 255) - 128) / 2);
            k->py.push_back(((float)(p >> 8 & 255) - 128) / 2);
        }
    for (Kind& k : kinds) {
        if (k.mx.size() < 5) continue;
        auto mid = [](std::vector<float>& v) {
            std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
            return v[v.size() / 2];
        };
        printf("       %s, %zu tiles: pushed by (%.1f, %.1f) px, misses the next frame by (%.0f, %.0f)\n", k.name, k.mx.size(),
               mid(k.px), mid(k.py), mid(k.mx), mid(k.my));
    }
}

// The mean difference of 8 x 8 averages: what stands where, without which wire of a mesh it is.
double Coarse(const Image& a, const Image& truth, uint32_t w, uint32_t h) {
    double sum = 0;
    uint64_t n = 0;
    for (uint32_t y = 0; y + 8 <= h; y += 8)
        for (uint32_t x = 0; x + 8 <= w; x += 8) {
            int d[3] = {};
            bool all = true;
            for (uint32_t i = 0; i < 64; ++i) {
                const size_t at = (size_t)(y + i / 8) * w + x + i % 8;
                all = all && truth[at] >> 24;
                for (int k = 0; k < 3; ++k) d[k] += (int)(a[at] >> (8 * k) & 255) - (int)(truth[at] >> (8 * k) & 255);
            }
            if (!all) continue;
            ++n;
            sum += (std::abs(d[0]) + std::abs(d[1]) + std::abs(d[2])) / 192.0;
        }
    return n ? sum / (double)n : 0;
}

// How much fine detail an image has: the mean difference of a pixel from its neighbours' average, and the same of the
// 2 x 2 averages, about what the headset's panel shows.
void Detail(const Image& m, uint32_t w, uint32_t h, double (&to)[2]) {
    std::vector<float> g(m.size());
    for (size_t i = 0; i < m.size(); ++i) g[i] = (float)((m[i] & 255) + (m[i] >> 8 & 255) + (m[i] >> 16 & 255)) / 3;
    for (int k = 0; k < 2; ++k) {
        double sum = 0;
        uint64_t n = 0;
        for (uint32_t y = 1; y + 1 < h; ++y)
            for (uint32_t x = 1; x + 1 < w; ++x, ++n) {
                const size_t i = (size_t)y * w + x;
                sum += std::fabs(g[i] - (g[i - 1] + g[i + 1] + g[i - w] + g[i + w]) / 4);
            }
        to[k] = sum / (double)std::max<uint64_t>(1, n);
        std::vector<float> half((size_t)(w / 2) * (h / 2));
        for (uint32_t y = 0; y < h / 2; ++y)
            for (uint32_t x = 0; x < w / 2; ++x) {
                const size_t i = (size_t)(2 * y) * w + 2 * x;
                half[(size_t)y * (w / 2) + x] = (g[i] + g[i + 1] + g[i + w] + g[i + w + 1]) / 4;
            }
        g = half, w /= 2, h /= 2;
    }
}

void Save(const std::filesystem::path& p, const Image& px, uint32_t w, uint32_t h) {
    if (px.empty()) return;
    const uint32_t row = (w * 3 + 3) & ~3u;
    BITMAPFILEHEADER f{};
    f.bfType = 0x4D42;
    f.bfOffBits = sizeof(f) + sizeof(BITMAPINFOHEADER);
    f.bfSize = f.bfOffBits + row * h;
    BITMAPINFOHEADER i{};
    i.biSize = sizeof(i);
    i.biWidth = (LONG)w;
    i.biHeight = -(LONG)h;
    i.biPlanes = 1;
    i.biBitCount = 24;
    std::ofstream o(p, std::ios::binary);
    o.write((const char*)&f, sizeof(f));
    o.write((const char*)&i, sizeof(i));
    std::vector<uint8_t> line(row);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x)
            for (int k = 0; k < 3; ++k) line[(size_t)x * 3 + k] = (uint8_t)(px[(size_t)y * w + x] >> (16 - 8 * k));
        o.write((const char*)line.data(), row);
    }
}

// The GPU time of one eye's draw, milliseconds: the median of `n`.
double Time(const fgwarp::EyeSource& s, ID3D11Texture2D* target, DXGI_FORMAT format, int n) {
    ComPtr<ID3D11Query> disjoint, from, to;
    const D3D11_QUERY_DESC dj{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, ts{D3D11_QUERY_TIMESTAMP, 0};
    g_dev->CreateQuery(&dj, &disjoint);
    g_dev->CreateQuery(&ts, &from);
    g_dev->CreateQuery(&ts, &to);
    std::vector<double> ms;
    for (int i = 0; i < n; ++i) {
        g_ctx->Begin(disjoint.Get());
        g_ctx->End(from.Get());
        fgwarp::Draw(g_ctx.Get(), 0, s, target, format, 0.5f);
        g_ctx->End(to.Get());
        g_ctx->End(disjoint.Get());
        g_ctx->Flush();
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d{};
        UINT64 a = 0, b = 0;
        while (g_ctx->GetData(disjoint.Get(), &d, sizeof(d), 0) != S_OK) SwitchToThread();
        while (g_ctx->GetData(from.Get(), &a, sizeof(a), 0) != S_OK) SwitchToThread();
        while (g_ctx->GetData(to.Get(), &b, sizeof(b), 0) != S_OK) SwitchToThread();
        if (!d.Disjoint && d.Frequency) ms.push_back((double)(b - a) * 1000 / (double)d.Frequency);
    }
    if (ms.empty()) return -1;
    std::nth_element(ms.begin(), ms.begin() + ms.size() / 2, ms.end());
    return ms[ms.size() / 2];
}

void Done() {
    fgwarp::Release();
    g_ctx.Reset();
    g_dev.Reset();
}

}  // namespace

int RunFramegenReplay(const char* file, const char* outFolder) {
    std::vector<Frame> frames;
    if (!Load(file, frames) || frames.size() < 2) {
        printf("%s is not a complete capture of this version\n", file);
        return 1;
    }
    if (!Device()) return 1;
    const fgcapture::Header& first = frames[0].h;
    printf("%s: %zu frames, eye %u x %u, crop %u x %u at (%u, %u), outer %u x %u, focus %u x %u\n", file, frames.size(),
           first.w, first.h, first.cw, first.ch, first.x, first.y, first.outer.w, first.outer.h, first.focus.w, first.focus.h);
    for (const Frame& f : frames) {
        const Step world = StepOf(f, 4, 3000), cockpit = StepOf(f, 0.1f, 1.6f);
        printf("  step %.1f ms", (double)(f.h.time - f.h.beforeTime) / 1e6);
        for (const Step* s : {&world, &cockpit})
            if (s->ok)
                printf("; %s turned (%.3f, %.3f, %.3f) deg, moved (%.3f, %.3f, %.3f) m, fit %.2f px", s == &world ? "world" : "cockpit",
                       s->turn[0], s->turn[1], s->turn[2], s->move[0], s->move[1], s->move[2], s->off);
        printf("\n");
    }
    Replay r;
    Error sumRepeat, sumWarp;
    double coarseRepeat = 0, coarseWarp = 0;
    int n = 0;
    for (size_t i = 0; i < frames.size(); ++i) {
        const Frame& f = frames[i];
        const fgwarp::EyeSource s = r.Source(f);
        const Image half = r.Draw(f, s, f.h.fraction);
        if (half.empty()) return 1;
        double game[2], ours[2];
        Detail(f.colour, f.h.cw, f.h.ch, game);
        Detail(half, f.h.cw, f.h.ch, ours);
        printf("  frame %zu: the generated frame has %.0f%% of the game's fine detail, %.0f%% at half the size\n", i,
               100 * ours[0] / game[0], 100 * ours[1] / game[1]);
        if (f.h.inserted) {
            Image truth = f.inserted;
            for (uint32_t& p : truth) p |= 0xFF000000u;
            const Error e = Compare(half, truth);
            printf("  frame %zu: the replay against the game's generated frame: mean %.2f, %.3f%% far off\n", i, e.mean, 100 * e.far_);
        }
        if (i + 1 == frames.size() || frames[i + 1].h.beforeTime != f.h.time) continue;
        const Image whole = r.Draw(f, s, 1.0f), next = Turned(f, frames[i + 1]);
        Image map;
        const Error repeat = Compare(f.colour, next), warp = Compare(whole, next, &map);
        printf("  frame %zu, fraction %.2f: the next frame from it repeated: mean %.2f, %.2f%% far off; moved on: mean %.2f, "
               "%.2f%% far off\n", i, f.h.fraction, repeat.mean, 100 * repeat.far_, warp.mean, 100 * warp.far_);
        Image push, distance;
        Told(f, push, distance);
        Misses(f, whole, next, push);
        coarseRepeat += Coarse(f.colour, next, f.h.cw, f.h.ch);
        coarseWarp += Coarse(whole, next, f.h.cw, f.h.ch);
        sumRepeat.mean += repeat.mean, sumRepeat.far_ += repeat.far_;
        sumWarp.mean += warp.mean, sumWarp.far_ += warp.far_;
        ++n;
        if (outFolder && i == 1) {
            const std::filesystem::path out = outFolder;
            std::filesystem::create_directories(out);
            const uint32_t w = f.h.cw, h = f.h.ch;
            Save(out / "1_frame.bmp", f.colour, w, h);
            Save(out / "2_generated.bmp", half, w, h);
            Save(out / "3_moved_on.bmp", whole, w, h);
            Save(out / "4_next.bmp", next, w, h);
            Save(out / "5_difference.bmp", map, w, h);
            Save(out / "6_push.bmp", push, w, h);
            Save(out / "7_distance.bmp", distance, w, h);
        }
    }
    if (n)
        printf("  average: repeated mean %.2f, %.2f%% far off, by 8 x 8 %.2f; moved on mean %.2f, %.2f%% far off, by 8 x 8 %.2f; "
               "eyes with optical flow %llu\n", sumRepeat.mean / n, 100 * sumRepeat.far_ / n, coarseRepeat / n, sumWarp.mean / n,
               100 * sumWarp.far_ / n, coarseWarp / n, (unsigned long long)fgwarp::GetStats().withFlow);
    r.Draw(frames[0], r.Source(frames[0]), 0.5f);
    printf("  GPU time of an eye: %.3f ms\n", Time(r.Source(frames[1]), r.target.Get(), (DXGI_FORMAT)first.format, 60));
    r = Replay{};
    Done();
    return 0;
}

int RunFramegenBench(float focusMultiplier, const char* outFolder) {
    if (!Device()) return 1;
    // The Dream Air's eye with DLSS upscaling outer; a road, a wall and cars in front of it. The focus view at
    // focusMultiplier times the eye's density in its window.
    const uint32_t w = 6036, h = 5060;
    const float tan[4] = {-1.3448f, 1.1249f, 1.0307f, -1.0307f}, window[4] = {-0.43f, 0.31f, 0.30f, -0.32f};
    const uint32_t fw = (uint32_t)std::lround(1811 * focusMultiplier), fh = (uint32_t)std::lround(1518 * focusMultiplier);
    auto half = [](float f) -> uint32_t {
        if (std::fabs(f) < 1e-4f) return 0;
        int e = 0;
        const float m = std::frexp(std::fabs(f), &e);
        return (f < 0 ? 0x8000u : 0u) | (uint32_t)(e + 14) << 10 | (uint32_t)((m * 2 - 1) * 1024);
    };
    // What stands at tangents (tx, ty): its distance (m) and sideways motion; car k, else -1.
    auto scene = [](float tx, float ty, float& z, float& sideways) {
        z = ty < -0.02f ? std::min(1.2f / -ty, 400.0f) : 400.0f, sideways = 0;  // the road, the backdrop
        int car = -1;
        for (int k = -3; k <= 3; ++k)
            if (std::fabs(tx - 0.3f * k) < 0.09f && std::fabs(ty + 0.03f) < 0.05f) z = 12, sideways = 0.03f * (k % 2 ? 1 : -1), car = k + 3;
        if (ty < -0.5f || std::fabs(tx) > 1.0f) z = 0.7f, car = -1;  // the cockpit
        return car;
    };
    auto view = [&](uint32_t vw, uint32_t vh, const float(&t)[4]) {
        fgcapture::ViewHeader v;
        v.w = vw;
        v.h = vh;
        v.depthTerms[1] = 0.015f;
        memcpy(v.tan, t, sizeof(v.tan));
        memcpy(v.prevTan, t, sizeof(v.prevTan));
        std::vector<uint32_t> motion, depth;
        for (uint32_t y = 0; y < vh; ++y)
            for (uint32_t x = 0; x < vw; ++x) {
                const float tx = t[0] + (x + 0.5f) / vw * (t[1] - t[0]), ty = t[2] - (y + 0.5f) / vh * (t[2] - t[3]);
                float z, sideways;
                scene(tx, ty, z, sideways);
                const float ahead = z == 0.7f ? 0 : 1.2f / z;  // 1.2 m a frame
                const float px = (tx * ahead + sideways) / (t[1] - t[0]) * vw, py = -ty * ahead / (t[2] - t[3]) * vh;
                motion.push_back(half(-px) | half(-py) << 16);
                const float d = 0.015f / z;
                uint32_t bits;
                memcpy(&bits, &d, 4);
                depth.push_back(bits);
            }
        return ViewOf(v, motion, depth);
    };
    // The picture: each surface with detail of a few pixels, some noise over all.
    fgwarp::EyeSource s;
    Image picture((size_t)w * h);
    uint32_t seed = 1;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const float tx = tan[0] + (x + 0.5f) / w * (tan[1] - tan[0]), ty = tan[2] - (y + 0.5f) / h * (tan[2] - tan[3]);
            float z, sideways;
            const int car = scene(tx, ty, z, sideways);
            float r, g, b;
            if (z == 0.7f) {
                r = g = b = std::sin(x * 0.9f) * std::sin(y * 0.7f) > 0 ? 70.0f : 40.0f;
            } else if (car >= 0) {
                const float stripe = std::sin((ty + 0.03f) * 1200) > 0 ? 1.0f : 0.6f;
                r = (120 + 20 * car) * stripe, g = 30 * stripe, b = (40 + 25 * car) * stripe;
            } else if (z < 400) {
                const float lane = std::fabs(std::fmod(std::fabs(tx * z) + 0.1f, 3.5f) - 0.1f) < 0.12f ? 1.0f : 0.0f;
                const float dash = std::fmod(z, 6.0f) < 3 ? 1.0f : 0.0f;
                r = g = b = 90 + 140 * lane * dash;
            } else {
                r = 70, g = std::sin(tx * 300) * std::sin(ty * 260) > 0 ? 170.0f : 110.0f, b = 200;
            }
            const float n = (float)((seed = seed * 1664525u + 1013904223u) >> 24) / 255.0f * 16 - 8;
            auto c = [&](float v) { return (uint32_t)std::clamp(v + n, 0.0f, 255.0f); };
            picture[(size_t)y * w + x] = 0xFF000000u | c(r) | c(g) << 8 | c(b) << 16;
        }
    s.colour = Texture(w, h, DXGI_FORMAT_R8G8B8A8_TYPELESS, picture.data());
    s.w = w;
    s.h = h;
    memcpy(s.tan, tan, sizeof(s.tan));
    s.outer = view(797, 668, tan);
    s.focus = view(fw, fh, window);
    s.hasFocus = true;
    s.feather = 0.2f;
    s.time = 1;
    const ComPtr<ID3D11Texture2D> target = Texture(w, h, DXGI_FORMAT_R8G8B8A8_TYPELESS);
    fgwarp::Draw(g_ctx.Get(), 0, s, target.Get(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 0.5f);  // the luma before
    s.time = 2;
    s.beforeTime = 1;
    printf("Frame generation's warp at %u x %u per eye, outer 797 x 668, focus %u x %u (%.2f): %.3f ms an eye, %.1f MB\n", w, h,
           fw, fh, focusMultiplier, Time(s, target.Get(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 200), fgwarp::GetStats().bytes / 1048576.0);
    if (outFolder) {  // the focus window of the generated frame
        const uint32_t x0 = (uint32_t)((window[0] - tan[0]) / (tan[1] - tan[0]) * w), x1 = (uint32_t)((window[1] - tan[0]) / (tan[1] - tan[0]) * w);
        const uint32_t y0 = (uint32_t)((tan[2] - window[2]) / (tan[2] - tan[3]) * h), y1 = (uint32_t)((tan[2] - window[3]) / (tan[2] - tan[3]) * h);
        Frame f;
        f.h.x = x0, f.h.y = y0, f.h.cw = x1 - x0, f.h.ch = y1 - y0, f.h.w = w, f.h.h = h;
        f.h.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        Replay r;
        r.target = target;
        const Image out = r.Draw(f, s, 0.5f);
        if (out.empty()) return 1;
        Image in(out.size());
        for (uint32_t y = 0; y < f.h.ch; ++y)
            memcpy(&in[(size_t)y * f.h.cw], &picture[(size_t)(y0 + y) * w + x0], f.h.cw * 4);
        const std::filesystem::path folder = outFolder;
        std::filesystem::create_directories(folder);
        Save(folder / "frame.bmp", in, f.h.cw, f.h.ch);
        Save(folder / "generated.bmp", out, f.h.cw, f.h.ch);
        std::ofstream raw(folder / "generated.raw", std::ios::binary);
        raw.write((const char*)out.data(), out.size() * 4);
        printf("  the focus window, %u x %u at (%u, %u): %s\n", f.h.cw, f.h.ch, x0, y0, folder.string().c_str());
    }
    s = {};
    Done();
    return 0;
}
