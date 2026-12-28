// --gpu-tasks: the GPU times of the engine's tasks (gpu.h) and the benchmark's spans.csv and tasks.csv (gpu_csv.h) on the
// default graphics card, without SteamVR and the proxy DLL.
#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <nvapi.h>

#include <atomic>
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

    // Pipeline statistics: one triangle over a 2048 x 2048 target in the span of outer L's G-buffer pass.
    {
        const char* const code = "float4 V(uint i : SV_VertexID) : SV_Position { return float4(i == 2 ? 3 : -1, i == 1 ? 3 : -1, 0, 1); }"
                                 "float4 P() : SV_Target { return 1; }";
        ComPtr<ID3DBlob> v, p;
        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11PixelShader> ps;
        ComPtr<ID3D11RenderTargetView> rtv;
        const bool made = SUCCEEDED(D3DCompile(code, strlen(code), nullptr, nullptr, nullptr, "V", "vs_5_0", 0, 0, &v, nullptr)) &&
                          SUCCEEDED(D3DCompile(code, strlen(code), nullptr, nullptr, nullptr, "P", "ps_5_0", 0, 0, &p, nullptr)) &&
                          SUCCEEDED(dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs)) &&
                          SUCCEEDED(dev->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps)) &&
                          SUCCEEDED(dev->CreateRenderTargetView(g_a.Get(), nullptr, &rtv));
        Check(made, "the triangle's shaders");
        const auto draw = [&](int frames, gpu::Result& last) {
            for (int i = 0; i < frames; ++i) {
                gpu::FrameStart(++no);
                gpu::SpanBegin(gpu::P1OuterL);
                const D3D11_VIEWPORT vp{0, 0, 2048, 2048, 0, 1};
                g_ctx->RSSetViewports(1, &vp);
                g_ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
                g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                g_ctx->VSSetShader(vs.Get(), nullptr, 0);
                g_ctx->PSSetShader(ps.Get(), nullptr, 0);
                g_ctx->Draw(3, 0);
                gpu::SpanEnd(gpu::P1OuterL);
                gpu::SpanBegin(gpu::P3OuterL);  // never ended: no result, and the next frame is measured again
                gpu::FrameEnd();
                g_ctx->Flush();
                Sleep(2);
                gpu::Result got[16];
                if (const int n = gpu::Take(got, 16)) last = got[n - 1];
            }
        };
        draw(12, skip);
        Check(!skip.stats[0].ok && skip.spanMs[gpu::P1OuterL] >= 0, "gpu_stats off: the span without counts");
        gpu::SetStats(true);
        gpu::Result counted;
        draw(20, counted);
        const gpu::PassStats& s = counted.stats[0];
        printf("  one triangle: vertex shader runs %llu, clipper %llu in, %llu out, pixel shader runs %llu, samples %llu\n", (unsigned long long)s.vsRuns,
               (unsigned long long)s.clipped, (unsigned long long)s.drawn, (unsigned long long)s.psRuns, (unsigned long long)s.samples);
        Check(s.ok && s.vsRuns == 3 && s.clipped == 1 && s.samples == 2048 * 2048 && s.psRuns >= 2048 * 2048, "gpu_stats on: the pass's counts");
        Check(!counted.stats[1].ok, "a pass that did not run has none");
        gpu::SetStats(false);
        g_ctx->ClearState();
        Read(no, 10, skip);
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

// --gpu-tasks-stress: both diagnosis settings as in a game, on a real device: more than 200 tasks a frame, occlusion queries of
// the "game" inside the measured passes and waited for, NVIDIA's view count switched inside them, and a second thread at
// the device and, with D3D11's multithread protection, at the immediate context. A frame that takes 10 s counts as a hang.
int RunGpuTasksStress() {
    static std::atomic<int> frame{0};
    static std::atomic<const char*> step{"start"};
    static std::atomic<bool> stop{false};
    ComPtr<ID3D11Device> dev;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &g_ctx))) {
        printf("D3D11CreateDevice failed\n");
        return 1;
    }
    const char* const code = "float4 V(uint i : SV_VertexID) : SV_Position { return float4(i == 2 ? 3 : -1, i == 1 ? 3 : -1, 0, 1); }"
                             "float4 P() : SV_Target { return 1; }";
    const CD3D11_TEXTURE2D_DESC td(DXGI_FORMAT_R8G8B8A8_UNORM, 1024, 1024, 2, 1, D3D11_BIND_RENDER_TARGET);
    const D3D11_QUERY_DESC occlusion{D3D11_QUERY_OCCLUSION, 0};
    const CD3D11_BUFFER_DESC bd(65536, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
    ComPtr<ID3DBlob> v, p;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Texture2D> target;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11Buffer> buffer;
    ComPtr<ID3D11Query> game[4][8];  // the game's own, by frame
    ComPtr<ID3D11Multithread> threads;
    bool ok = SUCCEEDED(D3DCompile(code, strlen(code), nullptr, nullptr, nullptr, "V", "vs_5_0", 0, 0, &v, nullptr)) &&
              SUCCEEDED(D3DCompile(code, strlen(code), nullptr, nullptr, nullptr, "P", "ps_5_0", 0, 0, &p, nullptr)) &&
              SUCCEEDED(dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs)) &&
              SUCCEEDED(dev->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps)) &&
              SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &target)) && SUCCEEDED(dev->CreateRenderTargetView(target.Get(), nullptr, &rtv)) &&
              SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &buffer)) && SUCCEEDED(g_ctx.As(&threads));
    for (auto& f : game)
        for (auto& q : f) ok = ok && SUCCEEDED(dev->CreateQuery(&occlusion, &q));
    if (!ok) return printf("GPU tasks stress: FAILED (setup)\n"), 1;
    NV_QUERY_MULTIVIEW_SUPPORT_PARAMS support{};
    support.version = NV_QUERY_MULTIVIEW_SUPPORT_PARAMS_VER;
    const bool mvr = NvAPI_Initialize() == NVAPI_OK && NvAPI_D3D_QueryMultiViewSupport(dev.Get(), &support) == NVAPI_OK && support.bMultiViewSupported;
    const auto views = [&](NvU32 n) {
        NV_MULTIVIEW_PARAMS m{};
        m.version = NV_MULTIVIEW_PARAMS_VER;
        m.numViews = n;
        for (NvU32 i = 0; i < 4; ++i) m.renderTargetIndexOffset[i] = i;
        if (mvr) NvAPI_D3D_SetMultiViewMode(g_ctx.Get(), &m);
    };
    std::thread watch([] {
        int last = -1;
        for (int still = 0; !stop.load();) {
            Sleep(100);
            const int now = frame.load();
            still = now == last ? still + 1 : 0;
            last = now;
            if (still < 100) continue;
            printf("GPU tasks stress: HANG in frame %d at: %s\n", now, step.load());
            fflush(stdout);
            ExitProcess(3);
        }
    });
    gpu::OnDevice(dev.Get());
    FILE *spans = tmpfile(), *tasks = tmpfile();
    int measured = 0;
    uint64_t no = 0;
    for (const bool protection : {false, true}) {
        threads->SetMultithreadProtected(protection);
        std::atomic<bool> done{false};
        std::thread other([&] {
            while (!done.load()) {
                ComPtr<ID3D11Buffer> b;
                dev->CreateBuffer(&bd, nullptr, &b);
                D3D11_MAPPED_SUBRESOURCE m{};
                if (protection && b && SUCCEEDED(g_ctx->Map(b.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                    memset(m.pData, 1, 4096);
                    g_ctx->Unmap(b.Get(), 0);
                }
                const int id = gpu::TaskId("a task of another thread");
                gpu::TaskEnd(gpu::TaskBegin(id));
            }
        });
        gpu::SetTasks(true);
        gpu::SetStats(true);
        for (int f = 0; f < 700; ++f, ++frame) {
            step = "FrameStart (the results of earlier frames)";
            gpu::FrameStart(++no);
            const D3D11_VIEWPORT vp{0, 0, 1024, 1024, 0, 1};
            g_ctx->RSSetViewports(1, &vp);
            g_ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
            g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g_ctx->VSSetShader(vs.Get(), nullptr, 0);
            g_ctx->PSSetShader(ps.Get(), nullptr, 0);
            for (int s = 0; s < gpu::kStats; ++s) {
                step = "a measured pass";
                const int outer = gpu::TaskBegin(gpu::TaskId("a group"));
                gpu::SpanBegin(gpu::kStatSpans[s]);
                for (int t = 0; t < 38; ++t) {
                    char name[32];
                    snprintf(name, sizeof(name), "task %d", s * 38 + t);
                    gpu::StepTimer timer(name);
                    const bool asked = t < 8 && s == 1;
                    if (asked) g_ctx->Begin(game[f & 3][t].Get());
                    views(2);
                    g_ctx->Draw(3, 0);
                    views(1);
                    g_ctx->Draw(3, 0);
                    if (asked) g_ctx->End(game[f & 3][t].Get());
                }
                gpu::SpanEnd(gpu::kStatSpans[s]);
                gpu::TaskEnd(outer);
            }
            gpu::FrameEnd();
            step = "the game's wait for its queries";
            for (int t = 0; t < 8 && f; ++t) {
                UINT64 n = 0;
                while (g_ctx->GetData(game[(f - 1) & 3][t].Get(), &n, sizeof(n), 0) == S_FALSE) SwitchToThread();
            }
            step = "Take and the CSV rows";
            gpu::Result r[16];
            for (int i = 0, n = gpu::Take(r, 16); i < n; ++i, ++measured)
                if (spans && tasks) gpucsv::Write(spans, tasks, r[i], 0);
        }
        step = "the other thread's end";
        done = true;
        other.join();
        printf("  700 frames %s: no hang, %d results so far\n", protection ? "with multithread protection, another thread at the context" : "with another thread at the device", measured);
    }
    gpu::SetTasks(false);
    gpu::SetStats(false);
    stop = true;
    watch.join();
    gpu::Release();
    if (spans) fclose(spans);
    if (tasks) fclose(tasks);
    g_ctx.Reset();
    Check(measured > 1200, "the results came");
    printf("GPU tasks stress%s: %s\n", mvr ? "" : " (without Multi-View Rendering)", g_bad ? "FAILED" : "OK");
    return g_bad ? 1 : 0;
}
