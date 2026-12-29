// The GPU times of one stats interval for the mod's log: sums of the render library's results and their text.
#pragma once

#include <cstdint>
#include <string>

#include "gpu.h"

namespace sqvfr_mod {

class GpuTimes {
public:
    void Add(const qvfr::gpu::Result& r);
    void Reset() { *this = GpuTimes{}; }

    // For the stats line: the whole frame, the views where they were measured (gpu_spans=1) and the upscaling's part.
    std::string Summary() const;
    // Every span that ran, "" for none; the count of frames where a span did not run in all of them.
    std::string Spans(const char* (*name)(int)) const;

private:
    struct Sum {
        double ms = 0;
        uint32_t n = 0;
        void Add(float v) {
            if (v < 0) return;  // did not run
            ms += v;
            ++n;
        }
        double Average() const { return n ? ms / n : 0; }
    };
    Sum frame_, phase_[qvfr::gpu::kPhases], span_[qvfr::gpu::kSpans];
};

}  // namespace sqvfr_mod
