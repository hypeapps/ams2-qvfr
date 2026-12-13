#include "framegen_check.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>

namespace qvfr::fgcheck {

namespace {

constexpr double kDetail = 0.01;             // brightness step to a neighbour that counts as detail (full range 1)
constexpr double kMoved = 0.5;               // px
constexpr double kNearM = 1.5, kFarM = 200;  // closer: the player's car, which moves with the camera
constexpr int kUnknowns = 11;

// A still point's vector: X = (u, v, 1, 1 / distance), its last place = (a X / c X, b X / c X), c[2] = 1.
struct Fit {
    bool ok = false;
    double m[kUnknowns] = {};  // a0..a3, b0..b3, c0, c1, c3
    double scale = 1;          // of 1 / distance
    double w = 1, h = 1;
    bool At(double x, double y, double dist, double& mx, double& my) const {
        const double u = 2 * x / w - 1, v = 2 * y / h - 1, d = scale / dist;
        const double q = m[8] * u + m[9] * v + 1 + m[10] * d;
        if (!ok || !(std::fabs(q) > 1e-6)) return false;
        const double pu = (m[0] * u + m[1] * v + m[2] + m[3] * d) / q;
        const double pv = (m[4] * u + m[5] * v + m[6] + m[7] * d) / q;
        mx = (pu - u) * w / 2;
        my = (pv - v) * h / 2;
        return std::isfinite(mx) && std::isfinite(my);
    }
};

bool Solve(double a[kUnknowns][kUnknowns + 1], double out[kUnknowns]) {
    for (int c = 0; c < kUnknowns; ++c) {
        int p = c;
        for (int r = c + 1; r < kUnknowns; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[p][c])) p = r;
        if (std::fabs(a[p][c]) < 1e-14) return false;
        if (p != c)
            for (int k = 0; k <= kUnknowns; ++k) std::swap(a[c][k], a[p][k]);
        for (int r = 0; r < kUnknowns; ++r) {
            if (r == c) continue;
            const double f = a[r][c] / a[c][c];
            for (int k = c; k <= kUnknowns; ++k) a[r][k] -= f * a[c][k];
        }
    }
    for (int i = 0; i < kUnknowns; ++i) out[i] = a[i][kUnknowns] / a[i][i];
    return true;
}

double Percentile(std::vector<double>& v, double q) {
    if (v.empty()) return 0;
    const size_t k = (size_t)(q * (double)(v.size() - 1));
    std::nth_element(v.begin(), v.begin() + (ptrdiff_t)k, v.end());
    return v[k];
}

struct Point {
    double x, y, dist, mx, my, weight;
};

// Least squares with the points far off the last fit counting less and less, so other cars do not pull it.
Fit FitWorld(const Image& c) {
    Fit f;
    f.w = c.w;
    f.h = c.h;
    std::vector<Point> pts;
    const uint32_t step = std::max(1u, (uint32_t)std::sqrt((double)c.w * c.h / 20000.0));
    for (uint32_t y = step / 2; y < c.h; y += step)
        for (uint32_t x = step / 2; x < c.w; x += step) {
            const size_t i = (size_t)y * c.w + x;
            if (c.dist[i] > kNearM * 2) pts.push_back({x + 0.5, y + 0.5, c.dist[i], c.mx[i], c.my[i], 1});
        }
    if (pts.size() < 200) return f;
    std::vector<double> t;
    for (const Point& p : pts) t.push_back(p.dist);
    f.scale = Percentile(t, 0.5);
    for (int round = 0; round < 12; ++round) {
        double a[kUnknowns][kUnknowns + 1] = {};
        for (const Point& p : pts) {
            const double u = 2 * p.x / f.w - 1, v = 2 * p.y / f.h - 1, d = f.scale / p.dist;
            const double pu = u + 2 * p.mx / f.w, pv = v + 2 * p.my / f.h;
            const double row[2][kUnknowns] = {{u, v, 1, d, 0, 0, 0, 0, -pu * u, -pu * v, -pu * d},
                                              {0, 0, 0, 0, u, v, 1, d, -pv * u, -pv * v, -pv * d}};
            const double rhs[2] = {pu, pv};
            for (int e = 0; e < 2; ++e)
                for (int i = 0; i < kUnknowns; ++i) {
                    if (row[e][i] == 0) continue;
                    for (int j = 0; j < kUnknowns; ++j) a[i][j] += p.weight * row[e][i] * row[e][j];
                    a[i][kUnknowns] += p.weight * row[e][i] * rhs[e];
                }
        }
        // A camera that does not move leaves the distance unknown: a small pull towards "no change".
        const double none[kUnknowns] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0};
        for (int i = 0; i < kUnknowns; ++i) {
            a[i][i] += 1e-6 * (double)pts.size();
            a[i][kUnknowns] += 1e-6 * (double)pts.size() * none[i];
        }
        if (!Solve(a, f.m)) return f;
        f.ok = true;
        std::vector<double> r;
        for (const Point& p : pts) {
            double mx, my;
            r.push_back(f.At(p.x, p.y, p.dist, mx, my) ? std::hypot(mx - p.mx, my - p.my) : 1e9);
        }
        std::vector<double> s = r;
        const double limit = std::max(0.3, 4 * Percentile(s, 0.5));
        for (size_t i = 0; i < pts.size(); ++i) {
            const double k = r[i] / limit;
            pts[i].weight = 1 / ((1 + k * k) * (1 + k * k));
        }
    }
    return f;
}

struct Sampler {
    const std::vector<float>& v;
    int w, h;
    // Bilinear at pixel position (x, y); false outside the image.
    bool At(double x, double y, double& out) const {
        const double fx = x - 0.5, fy = y - 0.5;
        if (!(fx >= 0 && fy >= 0 && fx <= w - 1 && fy <= h - 1)) return false;
        const int x0 = std::min((int)fx, w - 2), y0 = std::min((int)fy, h - 2);
        const double ax = fx - x0, ay = fy - y0;
        const float* p = v.data() + (size_t)y0 * w + x0;
        out = (p[0] * (1 - ax) + p[1] * ax) * (1 - ay) + (p[w] * (1 - ax) + p[w + 1] * ax) * ay;
        return true;
    }
};

void Finish(Errors& e) {
    if (!e.n) return;
    for (double* d : {&e.still, &e.vectors, &e.noJitter, &e.badJitter, &e.camera}) *d *= 100.0 / (double)e.n;
}

}  // namespace

Result Compare(const Image& cur, const Image& prev, std::vector<uint8_t>* ownMask) {
    Result r;
    const size_t n = (size_t)cur.w * cur.h;
    if (cur.w < 8 || cur.h < 8 || cur.w != prev.w || cur.h != prev.h || cur.light.size() != n || prev.light.size() != n ||
        cur.mx.size() != n || cur.my.size() != n || cur.dist.size() != n)
        return r;
    // HDR brightness into 0..1 around the image's middle.
    std::vector<double> t;
    for (size_t i = 0; i < n; i += 7)
        if (cur.light[i] > 0 && std::isfinite(cur.light[i])) t.push_back(cur.light[i]);
    const double mid = std::max(Percentile(t, 0.5), 1e-9);
    auto tone = [&](const std::vector<float>& in) {
        std::vector<float> out(n);
        for (size_t i = 0; i < n; ++i) {
            const double v = std::isfinite(in[i]) && in[i] > 0 ? in[i] : 0;
            out[i] = (float)(v / (v + mid));
        }
        return out;
    };
    const std::vector<float> a = tone(cur.light), b = tone(prev.light);
    const Sampler before{b, (int)prev.w, (int)prev.h};
    const Fit fit = FitWorld(cur);
    const double jx = prev.jitter[0] - cur.jitter[0], jy = prev.jitter[1] - cur.jitter[1];

    if (ownMask) ownMask->assign(n, 0);
    std::vector<double> lengths, dist, off;
    for (uint32_t y = 1; y + 1 < cur.h; ++y)
        for (uint32_t x = 1; x + 1 < cur.w; ++x) {
            const size_t i = (size_t)y * cur.w + x;
            const double px = x + 0.5, py = y + 0.5, mx = cur.mx[i], my = cur.my[i], len = std::hypot(mx, my);
            r.maxPx = std::max(r.maxPx, len);
            double fx = 0, fy = 0;
            const bool known = fit.ok && fit.At(px, py, cur.dist[i], fx, fy);
            const double apart = known ? std::hypot(fx - mx, fy - my) : 0;
            const bool world = cur.dist[i] > kNearM && cur.dist[i] < kFarM;
            const bool own = known && world && apart > std::max(1.0, 0.1 * std::hypot(fx, fy));
            if (own && ownMask) (*ownMask)[i] = 1;
            if ((x + y * 3) % 11 == 0) {
                lengths.push_back(len);
                dist.push_back(cur.dist[i]);
                if (known && world && !own) off.push_back(apart);
            }
            const double here = a[i];
            if (std::max(std::fabs(a[i + 1] - a[i - 1]), std::fabs(a[i + cur.w] - a[i - cur.w])) < kDetail) continue;
            double v[5];
            if (!before.At(px, py, v[0]) || !before.At(px + mx + jx, py + my + jy, v[1]) ||
                !before.At(px + mx, py + my, v[2]) || !before.At(px + mx - jx, py + my - jy, v[3]))
                continue;
            if (!known || !before.At(px + fx + jx, py + fy + jy, v[4])) v[4] = v[1];
            auto add = [&](Errors& e) {
                ++e.n;
                e.still += std::fabs(v[0] - here);
                e.vectors += std::fabs(v[1] - here);
                e.noJitter += std::fabs(v[2] - here);
                e.badJitter += std::fabs(v[3] - here);
                e.camera += std::fabs(v[4] - here);
            };
            add(r.all);
            if (len >= kMoved) add(r.moving);
            if (own) add(r.own);
        }
    Finish(r.all);
    Finish(r.moving);
    Finish(r.own);
    double sum = 0;
    for (double l : lengths) sum += l;
    r.meanPx = lengths.empty() ? 0 : sum / (double)lengths.size();
    r.fitted = off.size();
    r.fitMedianPx = Percentile(off, 0.5);
    r.fitP90Px = Percentile(off, 0.9);
    r.nearM = Percentile(dist, 0.01);
    r.medianM = Percentile(dist, 0.5);
    r.ok = true;
    return r;
}

std::string Describe(const Errors& e, bool camera) {
    if (!e.n) return "no pixels";
    char buf[256], cam[64] = "";
    if (camera) snprintf(cam, sizeof(cam), ", camera motion alone %.2f", e.camera);
    snprintf(buf, sizeof(buf), "%llu px: without vectors %.2f, with %.2f%s (jitter ignored %.2f, its sign swapped %.2f)",
             (unsigned long long)e.n, e.still, e.vectors, cam, e.noJitter, e.badJitter);
    return buf;
}

}  // namespace qvfr::fgcheck
