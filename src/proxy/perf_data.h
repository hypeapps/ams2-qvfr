// The performance overlay's values (fps_hud.h draws them, perf.h measures them). Plain data, no dependencies, so
// qvfr_proxy_smoke draws synthetic values.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace qvfr::perf {

// One closed frame of the game; < 0: not measured.
struct Sample {
    float intervalMs = -1;  // WaitGetPoses entry to the next
    float cpuMs = -1;       // the game's render thread: WaitGetPoses exit to the last Submit
    float gpuMs = -1;       // GPU span of the frame (gpu.h)
};

// The last second, the totals on track since the overlay opened (no menus, no loading) and the last frames (graphs).
// Negative values: unknown or not measured, and the overlay shows "--" or leaves the row out.
struct Snapshot {
    bool measuring = true;  // no full second since the overlay opened
    double hz = 0;          // the headset's refresh rate
    double shownFps = -1;        // with frame generation: the refreshes that showed something new
    int framesPerGameFrame = 1;  // 2 with frame generation: the game's budget is that many refreshes
    double fps = 0;         // the last second
    double avgFps = -1;     // on track since the overlay opened
    int64_t dropped = -1;   // frames the runtime showed again on track since the overlay opened
    double gpuMs = -1, cpuMs = -1;
    bool gpuTimingOff = false;  // [timing] gpu=0
    // NVIDIA GPU (NVAPI) and the adapter's video memory (Windows' GPU counters); under Wine, what those leave unknown
    // from Linux's files (perf_wine.h)
    int gpuLoad = -1, gpuTempC = -1, gpuClockMhz = -1;
    double vramUsedGb = -1, vramTotalGb = -1;
    double cpuLoad = -1;       // all logical processors
    std::vector<float> cores;  // each logical processor's load in %
    double ramUsedGb = -1, ramTotalGb = -1;
    double dlssMs = -1;   // DLSS (SR or DLAA) or FSR, every view of the frame; < 0 no row
    bool fsr = false;    // dlssMs is AMD FSR's
    bool dlss5 = false;   // DLSS5 on: its row
    double dlss5Ms = -1;  // its cost on the game's queue; < 0 none in the last second
    std::wstring clock;  // the local time in the user's Windows time format, without seconds
    std::vector<Sample> graph;  // the last frames, oldest first
};

}  // namespace qvfr::perf
