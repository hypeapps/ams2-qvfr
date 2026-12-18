#include "sky_dither.h"

#include <atomic>
#include <cmath>
#include <cstring>

#include "common.h"
#include "dxbc.h"

namespace qvfr::skydither {

namespace {

// frac(dot(pixel, kPattern)), centred on 0, times the luminance times kGame.
constexpr float kPattern[2] = {0.3125f, 0.527778f};
constexpr float kGame = 0.4f;   // +-20%
constexpr float kSoft = 0.06f;  // +-3%

std::atomic<unsigned> g_softened{0};
std::atomic<bool> g_unknownLogged{false};

bool HasPattern(const void* code, size_t len) {
    const auto* b = static_cast<const uint8_t*>(code);
    for (size_t i = 0; i + 8 <= len; i += 4) {
        float v[2];
        memcpy(v, b + i, sizeof(v));
        if (v[0] == kPattern[0] && std::fabs(v[1] - kPattern[1]) < 1e-5f) return true;
    }
    return false;
}

}  // namespace

bool Soften(const void* code, size_t len, std::vector<uint8_t>& out) {
    if (!code || !HasPattern(code, len)) return false;
    const float from[4] = {kGame, kGame, kGame, 0}, to[4] = {kSoft, kSoft, kSoft, 0};
    const int n = dxbc::ReplaceImmediate4(code, len, from, to, out);
    if (n != 1) {
        if (!g_unknownLogged.exchange(true))
            Log("Sky dither: a pixel shader (%zu bytes) has the pattern but its strength %d times; the game's dither stays",
                len, n);
        return false;
    }
    if (g_softened.fetch_add(1) == 0)
        Log("Sky dither: the sky's pixel shader (%zu bytes) gets a dither of +-%.0f%% in place of the game's +-%.0f%%", len,
            kSoft * 50, kGame * 50);
    return true;
}

unsigned Softened() { return g_softened.load(); }

}  // namespace qvfr::skydither
