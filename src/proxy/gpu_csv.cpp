#include "gpu_csv.h"

namespace qvfr::gpucsv {

namespace {

void Field(FILE* f, float ms) {
    if (ms >= 0)
        fprintf(f, ",%.3f", ms);
    else
        fputc(',', f);
}

}  // namespace

void WriteHeaders(FILE* spans, FILE* tasks) {
    fputs("frame,unix_ms,frame_ms", spans);
    for (int k = 0; k < gpu::kPhases; ++k) fprintf(spans, ",%s", gpu::PhaseName(k));
    for (int k = 0; k < gpu::kSpans; ++k) fprintf(spans, ",%s", gpu::SpanName(k));
    fputc('\n', spans);
    fputs("frame,order,task,start_ms,ms\n", tasks);
}

void Write(FILE* spans, FILE* tasks, const gpu::Result& r, double unixMs) {
    fprintf(spans, "%llu,%.1f", (unsigned long long)r.frame, unixMs);
    Field(spans, r.frameMs);
    for (const float ms : r.phaseMs) Field(spans, ms);
    for (const float ms : r.spanMs) Field(spans, ms);
    fputc('\n', spans);
    for (size_t i = 0; i < r.tasks.size(); ++i) {
        const gpu::TaskTime& t = r.tasks[i];
        if (t.ms < kMinTaskMs) continue;
        fprintf(tasks, "%llu,%zu,%s,%.3f,%.3f\n", (unsigned long long)r.frame, i, gpu::TaskName(t.id), t.startMs, t.ms);
    }
}

}  // namespace qvfr::gpucsv
