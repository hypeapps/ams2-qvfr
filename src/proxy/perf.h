// The performance overlay's measurements (perf_data.h). The render thread hands over every closed frame (frame.cpp)
// and, while the overlay is on, once a second the differences of the running totals (frame.h, nr.h, the runtime's
// repeated frames). A worker thread, only while the overlay is on, reads the GPU (NVAPI), the processor and memory once
// a second, draws the picture (fps_hud.h) ten times a second and publishes it; no GDI or NVAPI on the render thread.
#pragma once

#include "nr.h"
#include "perf_data.h"

namespace qvfr::perf {

// Render thread: a closed frame (frame.cpp ProcessFrames), with the GPU time of its DLSS steps (< 0 none).
void OnFrame(const Sample& s, float dlssMs);
// Render thread, every frame (WaitGetPoses): the hotkey's state, the second's totals, the worker's start.
void Tick();
void Shutdown();  // VR_Shutdown: the worker stops (it starts again with the overlay)

// DLSS5's cost on the game's queue between two running totals, per frame with NR.
struct NrCost {
    bool valid = false;  // images went through NR in between
    double totalMs = 0, modelMs = 0, queueMs = 0, guidesMs = 0, packMs = 0, unpackMs = 0, atlasMp = 0;
};
NrCost MeasureNr(const nr::Totals& prev, const nr::Totals& cur);
// Why no image went through NR (for a second without NrCost::valid).
const char* NrIdleNote();

}  // namespace qvfr::perf
