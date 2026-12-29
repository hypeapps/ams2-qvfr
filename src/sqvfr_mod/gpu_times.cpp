#include "gpu_times.h"

#include <cstdio>

namespace sqvfr_mod {

namespace gpu = qvfr::gpu;

void GpuTimes::Add(const gpu::Result& r) {
    frame_.Add(r.frameMs);
    for (int p = 0; p < gpu::kPhases; ++p) phase_[p].Add(r.phaseMs[p]);
    for (int s = 0; s < gpu::kSpans; ++s) span_[s].Add(r.spanMs[s]);
}

std::string GpuTimes::Summary() const {
    if (!frame_.n) return "GPU not measured";
    char b[160];
    std::snprintf(b, sizeof b, "GPU per frame %.2f ms", frame_.Average());
    std::string text = b;
    bool views = false;
    for (int p = gpu::OuterL; p <= gpu::FocusR; ++p) views |= phase_[p].n > 0;
    if (views) {
        std::snprintf(b, sizeof b, " (outer L %.2f, outer R %.2f, focus L %.2f, focus R %.2f)",
                      phase_[gpu::OuterL].Average(), phase_[gpu::OuterR].Average(), phase_[gpu::FocusL].Average(),
                      phase_[gpu::FocusR].Average());
        text += b;
    }
    double upscaling = 0;
    uint32_t runs = 0;
    for (int s = gpu::DlssOuterL; s <= gpu::DlssFocusR; ++s) {
        upscaling += span_[s].ms;
        runs += span_[s].n;
    }
    if (runs) {
        std::snprintf(b, sizeof b, ", upscaling %.2f ms", upscaling / frame_.n);
        text += b;
    }
    if (!views) text += " (each view: gpu_spans=1)";
    return text;
}

std::string GpuTimes::Spans(const char* (*name)(int)) const {
    std::string text;
    for (int s = 0; s < gpu::kSpans; ++s) {
        if (!span_[s].n) continue;
        char b[96];
        std::snprintf(b, sizeof b, "%s%s %.3f", text.empty() ? "" : ", ", name(s), span_[s].Average());
        text += b;
        if (span_[s].n != frame_.n) text += " (" + std::to_string(span_[s].n) + " frames)";
    }
    return text;
}

}  // namespace sqvfr_mod
