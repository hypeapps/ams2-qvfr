// --gpu-tasks: the GPU times of the engine's tasks (gpu.h) and the benchmark's spans.csv and tasks.csv (gpu_csv.h) on the
// default graphics card, without SteamVR and the proxy DLL.
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "common.h"
#include "gpu.h"
#include "gpu_csv.h"

namespace {

using Microsoft::WRL::ComPtr;
using namespace qvfr;

int g_bad = 0;
void Check(bool ok, const char* what) {
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_bad;
}

ComPtr<ID3D11DeviceContext> g_ctx;
ComPtr<ID3D11Texture2D> g_a, g_b;

void Work(int copies) {
    for (int i = 0; i < copies; ++i) g_ctx->CopyResource(i & 1 ? g_a.Get() : g_b.Get(), i & 1 ? g_b.Get() : g_a.Get());
}

int g_shadow, g_mirror, g_inner;

// One frame: 40 copies as the shadows, 10 as the mirror with 5 of them in a task of its own.
void Frame(uint64_t no) {
    gpu::FrameStart(no);
    const int shadow = gpu::TaskBegin(g_shadow);
    Work(40);
    gpu::TaskEnd(shadow);
    const int mirror = gpu::TaskBegin(g_mirror);
    Work(5);
    const int inner = gpu::TaskBegin(g_inner);
    Work(5);
    gpu::TaskEnd(inner);
    gpu::TaskEnd(mirror);
    gpu::FrameEnd();
}

// Frames until `want` of them were read back; the last one read goes to `last`.
int Read(uint64_t& no, int want, gpu::Result& last) {
    int got = 0;
    for (int i = 0; i < 400 && got < want; ++i) {
        Frame(++no);
        g_ctx->Flush();
        Sleep(2);
        gpu::Result r[16];
        const int n = gpu::Take(r, 16);
        if (n) last = r[n - 1];
        got += n;
    }
    return got;
}

std::string Text(FILE* f) {
    std::string s;
    char buf[4096];
    rewind(f);
    while (size_t n = fread(buf, 1, sizeof(buf), f)) s.append(buf, n);
    return s;
}

}  // namespace

int RunGpuTasks() {
    ComPtr<ID3D11Device> dev;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                 nullptr, &g_ctx))) {
        printf("D3D11CreateDevice failed\n");
        return 1;
    }
    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = 2048;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    dev->CreateTexture2D(&d, nullptr, &g_a);
    dev->CreateTexture2D(&d, nullptr, &g_b);
    gpu::OnDevice(dev.Get());
    if (!gpu::Enabled()) {
        printf("GPU timestamps are off in the settings of this test\n");
        return 1;
    }

    g_shadow = gpu::TaskId("outer L CShadowRenderTask");
    g_mirror = gpu::TaskId("outer L CHUDMirrorRender");
    g_inner = gpu::TaskId("CCustomFuncTask");
    Check(g_shadow >= 0 && g_mirror != g_shadow && gpu::TaskId("outer L CShadowRenderTask") == g_shadow,
          "a name keeps its id");
    Check(!strcmp(gpu::TaskName(g_mirror), "outer L CHUDMirrorRender") && !strcmp(gpu::TaskName(-1), "?"), "names by id");

    uint64_t no = 0;
    gpu::Result r;
    Check(Read(no, 3, r) >= 3 && r.frameMs > 0 && r.tasks.empty(), "off: frames without tasks");
    gpu::SetTasks(true);
    Check(gpu::TaskBegin(-1) == -1, "a task without an id is not measured");
    gpu::Result skip;
    Read(no, 10, skip);  // frames started before the switch
    Check(Read(no, 3, r) >= 3 && r.tasks.size() == 3, "on: every task of the frame");
    if (r.tasks.size() == 3) {
        const gpu::TaskTime &s = r.tasks[0], &m = r.tasks[1], &in = r.tasks[2];
        printf("  frame %.3f ms; shadows %.3f + %.3f, mirror %.3f + %.3f, inner %.3f + %.3f ms\n", r.frameMs, s.startMs,
               s.ms, m.startMs, m.ms, in.startMs, in.ms);
        Check(s.id == g_shadow && m.id == g_mirror && in.id == g_inner, "in the order they began");
        Check(s.ms > 2 * m.ms && m.ms > in.ms && in.ms > 0, "times follow the work, the outer task holds the inner one");
        Check(s.startMs >= 0 && m.startMs >= s.startMs + s.ms - 1e-3f && in.startMs + in.ms <= m.startMs + m.ms + 1e-3f &&
                  m.startMs + m.ms <= r.frameMs + 1e-3f,
              "starts lie in the frame");
    }

    FILE *spans = tmpfile(), *tasks = tmpfile();
    if (spans && tasks) {
        gpucsv::WriteHeaders(spans, tasks);
        gpu::Result row = r;
        row.tasks.push_back({g_inner, 1.0f, 0.001f});  // too short for a row
        gpucsv::Write(spans, tasks, row, 1767000000123.4);
        const std::string a = Text(spans), b = Text(tasks);
        std::vector<long> commas(1);
        for (const char c : a) {
            if (c == ',') ++commas.back();
            if (c == '\n') commas.push_back(0);
        }
        Check(commas.size() == 3 && commas[0] == commas[1] && commas[0] == 2 + gpu::kPhases + gpu::kSpans,
              "spans.csv: a column per phase and span in the header and the row");
        Check(a.find(",1767000000123.4,") != std::string::npos, "spans.csv: the frame's Unix time");
        Check(b.find(",0,outer L CShadowRenderTask,") != std::string::npos && b.find(",3,") == std::string::npos,
              "tasks.csv: a row per task, none for the short one");
        fclose(spans);
        fclose(tasks);
    } else {
        Check(false, "temporary files");
    }

    std::vector<int> entries;
    gpu::FrameStart(++no);
    for (int i = 0; i < 300; ++i) {
        entries.push_back(gpu::TaskBegin(g_inner));
        gpu::TaskEnd(entries.back());
    }
    const int open = gpu::TaskBegin(g_mirror);
    int other = 0;
    std::thread([&] { other = gpu::TaskBegin(g_mirror); }).join();
    gpu::FrameEnd();
    Check(entries[255] == 255 && entries[256] == -1 && open == -1, "at most 256 tasks in a frame");
    Check(other == -1, "another thread's task is not measured");

    gpu::FrameStart(++no);
    const int left = gpu::TaskBegin(g_shadow);
    gpu::FrameEnd();
    gpu::FrameStart(++no);
    gpu::TaskEnd(left);  // begun in the frame before
    gpu::FrameEnd();
    gpu::SetTasks(false);
    Read(no, 10, skip);
    Check(Read(no, 3, r) >= 3 && r.frameMs > 0 && r.tasks.empty(), "off again: frames without tasks");
    gpu::Release();
    g_a.Reset();
    g_b.Reset();
    g_ctx.Reset();
    printf("GPU tasks: %s\n", g_bad ? "FAILED" : "OK");
    return g_bad ? 1 : 0;
}
