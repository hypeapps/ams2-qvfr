// The two GPU files of a benchmark with [debug] gpu_tasks: spans.csv, a row per frame with every phase and span of
// gpu.h, and tasks.csv, a row per engine task that took GPU time. Unix time in ms joins them with other programs' logs.
#pragma once

#include <cstdio>

#include "gpu.h"

namespace qvfr::gpucsv {

constexpr float kMinTaskMs = 0.002f;  // shorter tasks get no row

void WriteHeaders(FILE* spans, FILE* tasks);
void Write(FILE* spans, FILE* tasks, const gpu::Result& r, double unixMs);

}  // namespace qvfr::gpucsv
