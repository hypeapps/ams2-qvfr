// Image check: does the focus image show what outer shows in the focus window? Once a second per eye a compute shader
// (shaders/image_check.hlsl) takes the mean brightness of kTilesX x kTilesY tiles over the shown focus window, in the
// focus image and in outer over the same area; the CPU compares the two grids a few frames later (asynchronous
// readback, no CPU wait). Log only: a mismatch that lasts gives a WARNING line, nothing is turned off.
// Measures:
//   rd   correlation of the differences between neighbouring tiles (the structure; drops fast when the focus image is
//        moved or scaled against outer: >= 0.93 on good game shots, <= 0.80 with the focus moved by 3% of the window);
//   r    correlation of the tile means;
//   mae  mean absolute difference of the tile means (0..1).
// An almost uniform outer (menu, loading, night sky) is not compared. A uniform focus over a structured outer (black
// focus) is a mismatch.
// Called by compose::Draw on the render thread; LogStats may come from another thread.
#pragma once

#include <d3d11.h>

#include <cstdint>

namespace qvfr::imgcheck {

constexpr int kTilesX = 32, kTilesY = 24, kTiles = kTilesX * kTilesY;
constexpr float kFlatSd = 0.03f;          // outer tile means with a smaller deviation: not compared
constexpr float kFocusFlatRatio = 0.25f;  // focus deviation under this share of outer's: a uniform focus, a mismatch
constexpr float kBadRd = 0.85f;           // structure correlation under this: a mismatch
constexpr int kWarnRun = 5;               // mismatches in a row in one eye for the WARNING

// The shown focus window (the focus window without its hidden margin) in both sources: texture uv = offset + w * scale
// for w = 0..1 over the shown window.
struct Window {
    float focusOffset[2] = {}, focusScale[2] = {};
    float outerOffset[2] = {}, outerScale[2] = {};
};

// For each composed eye, after the composition's draw and before its state is restored (the sources are bound only
// as shader resources then): takes the finished measurements and, when this eye is due, measures it. `outer`, `focus`:
// views of the sources in `viewFormat` (an _SRGB view gives linear values). The compute state it changes is restored.
void Frame(ID3D11DeviceContext* ctx, int eye, ID3D11ShaderResourceView* outer, ID3D11ShaderResourceView* focus,
           DXGI_FORMAT viewFormat, const Window& w);

enum class Kind { Match, Mismatch, FocusFlat, Flat };
struct Result {
    Kind kind = Kind::Flat;
    float rd = 0, r = 0, mae = 0, sdOuter = 0, sdFocus = 0;
};
// tiles: kTiles pairs (focus, outer), row by row.
Result Analyze(const float* tiles);

void LogStats(bool totals);  // one line per stats window, or the session total with the rd histogram
void Release();              // D3D11 objects (device change, VR_Shutdown); measurements in flight are dropped

// Smoke test: the interval between measurements of an eye (default 1000 ms) and the counts so far.
void SetIntervalMs(double ms);
struct Counts {
    uint64_t measured[2] = {}, compared = 0, flat = 0, bad = 0, warnings = 0, skipped = 0;
    Result last[2];
};
Counts GetCounts();

}  // namespace qvfr::imgcheck
