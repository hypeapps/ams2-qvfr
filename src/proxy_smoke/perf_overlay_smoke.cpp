// qvfr_proxy_smoke --perf-overlay: the performance overlay's picture (fps_hud.h Render) and place (PoseOf) without the
// game, from synthetic values. Both layouts must have their size, the top bar, the frame rate's colour and, with the
// columns, the graphs' green, yellow and red bars and the zone above the budget; the picture must change with the
// values, and the overlay must face the eyes, leaning by its tilt. With QVFR_PERF_BMP=<prefix> the pictures are saved as
// <prefix>_full.bmp, _minimal.bmp, _measuring.bmp, _slow.bmp, _slow_minimal.bmp, _framegen.bmp and
// _framegen_minimal.bmp, with their alpha. The settings app's previews (src/config/ui/overlay_*.png) are the first two
// as PNG.
#include <windows.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "fps_hud.h"

namespace {

// RGBA8 as Render returns it.
uint32_t Rgba(int r, int g, int b) {
    return (qvfr::hud::kAlpha << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
}

size_t Count(const std::vector<uint32_t>& px, uint32_t rgba) {
    size_t n = 0;
    for (uint32_t p : px) n += p == rgba;
    return n;
}

bool SaveBmp(const std::string& path, const std::vector<uint32_t>& rgba, uint32_t w, uint32_t h) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof(ih);
    ih.biWidth = (LONG)w;
    ih.biHeight = -(LONG)h;
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + w * h * 4;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    for (uint32_t p : rgba) {
        const uint32_t bgra = (p & 0xff000000u) | ((p & 0xff) << 16) | (p & 0xff00) | ((p >> 16) & 0xff);
        fwrite(&bgra, 4, 1, f);
    }
    fclose(f);
    return true;
}

qvfr::perf::Snapshot Values() {
    qvfr::perf::Snapshot v;
    v.measuring = false;
    v.hz = 90;
    v.fps = 89.6;
    v.avgFps = 88.4;
    v.dropped = 3;
    v.gpuMs = 9.46;
    v.cpuMs = 6.26;
    v.gpuLoad = 77;
    v.gpuTempC = 68;
    v.gpuClockMhz = 2737;
    v.vramUsedGb = 13.8;
    v.vramTotalGb = 31.4;
    v.cpuLoad = 41;
    for (int i = 0; i < 16; ++i) v.cores.push_back((float)(20 + 35 * std::fabs(std::sin(i * 1.3))));
    v.ramUsedGb = 26.6;
    v.ramTotalGb = 31.0;
    v.dlssMs = 0.62;
    v.dlss5 = true;
    v.dlss5Ms = 3.85;
    v.clock = L"11:19 AM";
    for (int i = 0; i < 300; ++i) {
        qvfr::perf::Sample s;
        s.gpuMs = (float)(9.2 + 0.6 * std::sin(i * 0.3));
        s.cpuMs = (float)(6.0 + 1.5 * std::sin(i * 0.5));
        s.intervalMs = 11.1f;
        if (i % 41 == 20) s.gpuMs = 14.5f;
        v.graph.push_back(s);
    }
    return v;
}

}  // namespace

int RunPerfOverlay() {
    using qvfr::hud::kWidth;
    constexpr double kDeg = 180 / 3.14159265358979323846;
    int fails = 0;
    qvfr::hud::Settings full, minimal;
    minimal.details = false;
    const qvfr::perf::Snapshot v = Values();

    uint32_t wFull = 0, hFull = 0, wMin = 0, hMin = 0;
    const auto t0 = std::chrono::steady_clock::now();
    const std::vector<uint32_t> a = qvfr::hud::Render(v, full, wFull, hFull);
    const auto t1 = std::chrono::steady_clock::now();
    const std::vector<uint32_t> b = qvfr::hud::Render(v, minimal, wMin, hMin);
    const auto t2 = std::chrono::steady_clock::now();
    uint32_t w2 = 0, h2 = 0;
    const std::vector<uint32_t> again = qvfr::hud::Render(v, full, w2, h2);
    const auto t3 = std::chrono::steady_clock::now();
    auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
    printf("Perf overlay: full %u x %u (%.2f ms, again %.2f ms), minimal %u x %u (%.2f ms)\n", wFull, hFull,
           ms(t1 - t0), ms(t3 - t2), wMin, hMin, ms(t2 - t1));
    if (wFull != kWidth || a.size() != (size_t)wFull * hFull || b.size() != (size_t)wMin * hMin ||
        hMin != qvfr::hud::kCompactHeight || wMin < 300 || wMin >= kWidth || hFull <= hMin ||
        hFull > qvfr::hud::kMaxHeight) {
        printf("Perf overlay: FAIL sizes\n");
        return 1;
    }
    if (ms(t3 - t2) > 20) {
        printf("Perf overlay: FAIL a full picture takes more than 20 ms\n");
        ++fails;
    }
    const size_t bar = Count(a, Rgba(21, 20, 24)), green = Count(a, Rgba(47, 217, 79)),
                 yellow = Count(a, Rgba(255, 204, 51)), red = Count(a, Rgba(226, 35, 26)),
                 zone = Count(a, Rgba(44, 19, 18)), greenMin = Count(b, Rgba(47, 217, 79));
    printf("Perf overlay: top bar %zu px, minimal tile green %zu px; green %zu, yellow %zu, red %zu px; zone above "
           "the budget %zu px\n",
           bar, greenMin, green, yellow, red, zone);
    if (bar < kWidth * 30 || greenMin < 2000 || green < 2000 || yellow < 20 || red < 100 || zone < 5000) {
        printf("Perf overlay: FAIL colours\n");
        ++fails;
    }
    const uint32_t corner = a[0] >> 24, middle = a[(size_t)kWidth * (hFull / 2) + kWidth / 2] >> 24,
                   cornerMin = b[wMin - 1] >> 24;
    if (corner != 0 || cornerMin != 0 || middle != qvfr::hud::kAlpha) {
        printf("Perf overlay: FAIL rounded corners (corner alpha %u, minimal %u, middle %u)\n", corner, cornerMin,
               middle);
        ++fails;
    }
    if (a != again) {
        printf("Perf overlay: FAIL the same values gave another picture\n");
        ++fails;
    }
    qvfr::perf::Snapshot slow = v;
    slow.fps = 61;
    slow.dlss5 = false;
    slow.dlssMs = -1;
    uint32_t wSlow = 0, hSlow = 0;
    const std::vector<uint32_t> c = qvfr::hud::Render(slow, minimal, wSlow, hSlow);
    // A red tile (green only in the small graphs, right of it).
    if (c[(size_t)wSlow * 30 + 8] != Rgba(226, 35, 26) || Count(c, Rgba(226, 35, 26)) < 2000) {
        printf("Perf overlay: FAIL 61 of 90 fps is not red\n");
        ++fails;
    }
    uint32_t wNoDlss = 0, hNoDlss = 0;
    const std::vector<uint32_t> d = qvfr::hud::Render(slow, full, wNoDlss, hNoDlss);
    if (hNoDlss >= hFull) {
        printf("Perf overlay: FAIL no shorter picture without DLSS rows (%u >= %u)\n", hNoDlss, hFull);
        ++fails;
    }
    qvfr::perf::Snapshot empty;
    uint32_t wEmpty = 0, hEmpty = 0;
    const std::vector<uint32_t> e = qvfr::hud::Render(empty, full, wEmpty, hEmpty);
    if (e.empty() || hEmpty < hMin) {
        printf("Perf overlay: FAIL no picture while measuring\n");
        ++fails;
    }
    // Frame generation: the game at half the refresh is on its budget (green), the tile has both rates.
    qvfr::perf::Snapshot fg = v;
    fg.fps = 45;
    fg.shownFps = 90;
    fg.framesPerGameFrame = 2;
    uint32_t wFg = 0, hFg = 0, wFgMin = 0, hFgMin = 0;
    const std::vector<uint32_t> f = qvfr::hud::Render(fg, full, wFg, hFg), fMin = qvfr::hud::Render(fg, minimal, wFgMin, hFgMin);
    if (f[(size_t)wFg * 30 + 8] != Rgba(47, 217, 79) || wFgMin <= wMin || wFgMin >= kWidth) {
        printf("Perf overlay: FAIL frame generation's tile (minimal %u px wide, %u without)\n", wFgMin, wMin);
        ++fails;
    }
    // fpsVR's head-locked overlay (0.45 m ahead, 0.20 m down, face 15 degrees up) is PoseAt(0, -24, -9).
    {
        const qvfr::hud::Pose p = qvfr::hud::PoseAt(0, -24, -9);
        const double dist = std::sqrt(p.pos[0] * p.pos[0] + p.pos[1] * p.pos[1] + p.pos[2] * p.pos[2]);
        const double toEye = -(p.rot[0][2] * p.pos[0] + p.rot[1][2] * p.pos[1] + p.rot[2][2] * p.pos[2]) / dist;
        const double lean = std::acos(std::clamp(toEye, -1.0, 1.0)) * kDeg, faceUp = std::asin(p.rot[1][2]) * kDeg;
        const double q = p.quat[0] * p.quat[0] + p.quat[1] * p.quat[1] + p.quat[2] * p.quat[2] + p.quat[3] * p.quat[3];
        printf("Perf overlay: fpsVR place (%.3f, %.3f, %.3f) m, %.2f m away, face %.1f deg up, leaning %.1f deg\n",
               p.pos[0], p.pos[1], p.pos[2], dist, faceUp, lean);
        if (std::fabs(dist - qvfr::hud::kDistanceM) > 1e-3 || std::fabs(lean - 9) > 0.1 || std::fabs(q - 1) > 1e-3 ||
            std::fabs(p.pos[1] + 0.20) > 0.005 || std::fabs(p.pos[2] + 0.45) > 0.005 || std::fabs(faceUp - 15) > 0.5) {
            printf("Perf overlay: FAIL fpsVR place\n");
            ++fails;
        }
    }
    // The four places: on their side of the view, each facing the eyes within 10 degrees.
    for (int i = 0; i < qvfr::hud::Custom; ++i) {
        qvfr::hud::Settings s = full;
        s.position = i;
        const qvfr::hud::Pose p = qvfr::hud::PoseOf(s);
        const double dist = std::sqrt(p.pos[0] * p.pos[0] + p.pos[1] * p.pos[1] + p.pos[2] * p.pos[2]);
        const double toEye = -(p.rot[0][2] * p.pos[0] + p.rot[1][2] * p.pos[1] + p.rot[2][2] * p.pos[2]) / dist;
        const double right = std::atan2(p.pos[0], -p.pos[2]) * kDeg, up = std::asin(p.pos[1] / dist) * kDeg;
        const double lean = std::acos(std::clamp(toEye, -1.0, 1.0)) * kDeg;
        printf("Perf overlay: %s: %.1f deg right, %.1f deg up, leaning %.1f deg\n", qvfr::hud::kPositionNames[i], right,
               up, lean);
        const bool side = i == qvfr::hud::Bottom ? up < -15
                          : i == qvfr::hud::Top  ? up > 15
                          : i == qvfr::hud::Left ? right < -20
                                                 : right > 20;
        if (!side || lean > 10) {
            printf("Perf overlay: FAIL place %s\n", qvfr::hud::kPositionNames[i]);
            ++fails;
        }
    }
    // A custom place: its angles and distance, as wide in the view as at the default distance; a preset's angles give the
    // preset's pose.
    {
        qvfr::hud::Settings s = full, bottom = full;
        s.position = qvfr::hud::Custom;
        const qvfr::hud::Pose same = qvfr::hud::PoseOf(s), preset = qvfr::hud::PoseOf(bottom);
        bool ok = std::equal(same.pos, same.pos + 3, preset.pos) && std::equal(same.quat, same.quat + 4, preset.quat);
        s.horizontalDeg = -15;
        s.verticalDeg = 5;
        s.distanceM = 0.98f;
        const qvfr::hud::Pose p = qvfr::hud::PoseOf(s);
        const double dist = std::sqrt(p.pos[0] * p.pos[0] + p.pos[1] * p.pos[1] + p.pos[2] * p.pos[2]);
        const double right = std::atan2(p.pos[0], -p.pos[2]) * kDeg, up = std::asin(p.pos[1] / dist) * kDeg;
        ok = ok && std::fabs(dist - 0.98) < 1e-3 && std::fabs(right + 15) < 0.1 && std::fabs(up - 5) < 0.1 &&
             std::fabs(qvfr::hud::QuadWidthM(s) - 2 * qvfr::hud::QuadWidthM(bottom)) < 1e-4;
        s.horizontalDeg = 200;
        s.distanceM = 0;
        s = qvfr::hud::Sanitize(s);
        ok = ok && s.horizontalDeg == qvfr::hud::kMaxHorizontalDeg && s.distanceM == qvfr::hud::kMinDistanceM;
        printf("Perf overlay: custom place: %.1f deg right, %.1f deg up, %.2f m away\n", right, up, dist);
        if (!ok) {
            printf("Perf overlay: FAIL custom place\n");
            ++fails;
        }
    }
    // Gaze fade: on the overlay it stays, straight ahead it fades to 10% in about 0.2 s, without a gaze it comes back.
    {
        qvfr::hud::Settings s = minimal;
        s.enabled = s.gazeFade = true;
        qvfr::hud::Configure(s);
        qvfr::hud::Publish(b, wMin, hMin);
        double t = 0;
        auto run = [&](bool ok, float x, float y, double forMs) {
            for (const double end = t + forMs; t < end; t += 11) qvfr::hud::UpdateGaze(ok, x, y, t);
            return qvfr::hud::Opacity();
        };
        // On: the overlay's edge plus 3 degrees, inside the margin; away: straight ahead.
        const float on = run(true, 3, -21.5f, 500), off = run(true, 0, 0, 700), held = run(true, 0, -18, 60);
        const float lost = run(false, 0, 0, 400), soon = run(true, 0, 0, 150);
        printf("Perf overlay: gaze fade: on %.2f, away %.2f, back for 60 ms %.2f, no gaze %.2f, away for 150 ms %.2f\n",
               on, off, held, lost, soon);
        if (on != 1 || std::fabs(off - qvfr::hud::kFadedOpacity) > 1e-3 || held <= off || lost != 1 || soon != 1) {
            printf("Perf overlay: FAIL gaze fade\n");
            ++fails;
        }
        s.enabled = false;
        qvfr::hud::Configure(s);
        qvfr::hud::ClearPicture();
    }
    if (const char* prefix = getenv("QVFR_PERF_BMP")) {
        const std::string sp = prefix;
        const bool ok = SaveBmp(sp + "_full.bmp", a, wFull, hFull) && SaveBmp(sp + "_minimal.bmp", b, wMin, hMin) &&
                        SaveBmp(sp + "_measuring.bmp", e, wEmpty, hEmpty) &&
                        SaveBmp(sp + "_slow.bmp", d, wNoDlss, hNoDlss) &&
                        SaveBmp(sp + "_slow_minimal.bmp", c, wSlow, hSlow) &&
                        SaveBmp(sp + "_framegen.bmp", f, wFg, hFg) &&
                        SaveBmp(sp + "_framegen_minimal.bmp", fMin, wFgMin, hFgMin);
        printf("Perf overlay: pictures %s %s_*.bmp\n", ok ? "saved to" : "NOT saved to", prefix);
    }
    printf("Perf overlay: %s\n", fails ? "FAIL" : "OK");
    return fails ? 1 : 0;
}
