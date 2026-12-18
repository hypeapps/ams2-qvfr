// --framegen-openvr <openvr_api.dll> <out.csv> <seconds>[@<width>x<height>] {off|2x|auto <ms of CPU> <ms of GPU>}...:
// frame generation on the OpenVR path (framegen_vr.cpp) with SteamVR, without the game. The same made-up game as
// --framegen-headset (bars that pass by, vectors and depth, a load of so many ms of CPU and GPU), which calls
// WaitGetPoses and Submit the way the proxy's wrappers do. One line per step: what the game managed, what went out, and
// SteamVR's own count of the frames shown and reprojected in it (IVRCompositor_029::GetCumulativeStats).
#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <dbghelp.h>
#include <tlhelp32.h>

#include <atomic>
#include <thread>
#include <openvr.h>  // 0.9.12
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../render/common.h"
#include "../proxy/ini_config.h"
#include "../proxy/compose.h"
#include "../proxy/framegen.h"
#include "../render/framegen_inputs.h"
#include "../proxy/framegen_vr.h"
#include "../render/gpu.h"
#include "../proxy/modern_vr.h"

namespace {

using Microsoft::WRL::ComPtr;
namespace fg = qvfr::framegen;
namespace in = qvfr::fginputs;

const char kShaders[] = R"(
cbuffer C : register(b0) { float4 k; };  // the bars' shift, the target's left edge in the eye
float4 VS(uint i : SV_VertexID) : SV_Position {
    const float2 u = float2((i << 1) & 2, i & 2);
    return float4(u * float2(2, -2) + float2(-1, 1), 0, 1);
}
float Load(float4 p : SV_Position) : SV_Target {
    float a = p.x * 0.001;
    [loop] for (int i = 0; i < 200; ++i) a = sin(a * 1.1 + p.y * 0.002);
    return a;
}
float4 Bars(float4 p : SV_Position) : SV_Target {
    const float b = frac((p.x + k.y - k.x) / 400) < 0.12 ? 0.35 : 0.05;
    return float4(b, b + 0.05 * frac(p.y / 64), b, 1);
})";

int Fail(const char* what, int r) {
    printf("%s: %d\n", what, r);
    return 1;
}
void Spin(double ms) {
    const double until = qvfr::NowMs() + ms;
    while (qvfr::NowMs() < until) YieldProcessor();
}
double Seconds() {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)f.QuadPart;
}
uint16_t Half(float f) {
    if (f == 0) return 0;
    int e = 0;
    const float m = std::frexp(std::fabs(f), &e);
    return (uint16_t)((f < 0 ? 0x8000 : 0) | std::max(0, e + 14) << 10 | (int)((m * 2 - 1) * 1024));
}

struct Timer {
    ComPtr<ID3D11Query> a, b, span;
    bool used = false;
    void Make(ID3D11Device* d) {
        const D3D11_QUERY_DESC t{D3D11_QUERY_TIMESTAMP, 0}, s{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        d->CreateQuery(&t, &a), d->CreateQuery(&t, &b), d->CreateQuery(&s, &span);
    }
    double Read(ID3D11DeviceContext* c) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d;
        UINT64 x, y;
        while (c->GetData(span.Get(), &d, sizeof(d), 0) != S_OK) Sleep(0);
        while (c->GetData(a.Get(), &x, 8, 0) != S_OK) Sleep(0);
        while (c->GetData(b.Get(), &y, 8, 0) != S_OK) Sleep(0);
        used = false;
        return d.Disjoint ? 0 : 1000.0 * (double)(y - x) / (double)d.Frequency;
    }
};

// A crash of the test: where, from the symbols, on the thread that crashed.
LONG WINAPI Crashed(EXCEPTION_POINTERS* e) {
    HANDLE p = GetCurrentProcess();
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
    SymInitialize(p, nullptr, TRUE);
    printf("crash 0x%08lX at %p\n", e->ExceptionRecord->ExceptionCode, e->ExceptionRecord->ExceptionAddress);
    void* frames[32];
    const USHORT n = RtlCaptureStackBackTrace(0, 32, frames, nullptr);
    for (USHORT i = 0; i < n; ++i) {
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256] = {};
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 off = 0;
        DWORD lineOff = 0;
        IMAGEHLP_LINE64 line{sizeof(line)};
        const bool named = SymFromAddr(p, (DWORD64)frames[i], &off, sym);
        const bool lined = SymGetLineFromAddr64(p, (DWORD64)frames[i], &lineOff, &line);
        printf("  %p %s+0x%llx %s:%lu\n", frames[i], named ? sym->Name : "?", (unsigned long long)off,
               lined ? line.FileName : "", lined ? line.LineNumber : 0);
    }
    fflush(stdout);
    return EXCEPTION_EXECUTE_HANDLER;
}

// Every thread's stack, when the test made no frame for a while.
void DumpThreads() {
    HANDLE p = GetCurrentProcess();
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
    SymInitialize(p, nullptr, TRUE);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te{sizeof(te)};
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
        HANDLE t = OpenThread(THREAD_ALL_ACCESS, FALSE, te.th32ThreadID);
        if (!t) continue;
        SuspendThread(t);
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_FULL;
        GetThreadContext(t, &ctx);
        STACKFRAME64 f{};
        f.AddrPC = {ctx.Rip, 0, AddrModeFlat};
        f.AddrFrame = {ctx.Rbp, 0, AddrModeFlat};
        f.AddrStack = {ctx.Rsp, 0, AddrModeFlat};
        printf("thread %lu\n", te.th32ThreadID);
        for (int i = 0; i < 24 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, p, t, &f, &ctx, nullptr, SymFunctionTableAccess64,
                                                SymGetModuleBase64, nullptr); ++i) {
            alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256] = {};
            auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
            sym->SizeOfStruct = sizeof(SYMBOL_INFO);
            sym->MaxNameLen = 255;
            DWORD64 off = 0;
            DWORD lineOff = 0;
            IMAGEHLP_LINE64 line{sizeof(line)};
            const bool named = SymFromAddr(p, f.AddrPC.Offset, &off, sym);
            const bool lined = SymGetLineFromAddr64(p, f.AddrPC.Offset, &lineOff, &line);
            printf("  %s+0x%llx %s:%lu\n", named ? sym->Name : "?", (unsigned long long)off, lined ? line.FileName : "",
                   lined ? line.LineNumber : 0);
        }
        ResumeThread(t);
        CloseHandle(t);
    }
    CloseHandle(snap);
    fflush(stdout);
}
std::atomic<double> g_lastFrame{0};

}  // namespace

int RunFramegenOpenVr(int argc, char** argv) {
    std::thread([] {
        for (;;) {
            Sleep(1000);
            const double last = g_lastFrame.load();
            if (last > 0 && Seconds() - last > 5) {
                printf("no frame for 5 s\n");
                DumpThreads();
                TerminateProcess(GetCurrentProcess(), 3);
            }
        }
    }).detach();
    SetUnhandledExceptionFilter(Crashed);
    if (argc < 6) return Fail("openvr_api.dll out.csv seconds {off|2x|auto cpu gpu}...", argc);
    const HMODULE dll = LoadLibraryA(argv[0]);
    const auto init = dll ? (uint32_t(*)(vr::EVRInitError*, vr::EVRApplicationType, const char*))GetProcAddress(dll, "VR_InitInternal2")
                          : nullptr;
    const auto getGeneric = dll ? GetProcAddress(dll, "VR_GetGenericInterface") : nullptr;
    const auto shutdown = dll ? (void (*)())GetProcAddress(dll, "VR_ShutdownInternal") : nullptr;
    if (!init || !getGeneric || !shutdown) return Fail("no openvr_api.dll", (int)GetLastError());
    vr::EVRInitError ie{};
    init(&ie, vr::VRApplication_Scene, nullptr);
    if (ie) return Fail("VR_Init", (int)ie);
    qvfr::modern::Init(reinterpret_cast<qvfr::modern::GetGenericFn>(getGeneric));
    if (!qvfr::modern::HasCompositor() || !qvfr::modern::HasSystem()) return Fail("no IVRCompositor_029 or IVRSystem_026", 0);
    // The size SteamVR asks for is in the log of modern::Init; the test's own default keeps the load comparable.
    UINT w = 4032, h = 3376;
    if (const char* size = strchr(argv[2], '@')) sscanf_s(size, "@%ux%u", &w, &h);
    w = w / 8 * 8, h = h / 8 * 8;
    const UINT fw = w * 2 / 5 / 8 * 8, fh = h * 2 / 5 / 8 * 8, fx = (w - fw) / 2, fy = (h - fh) / 2;
    printf("SteamVR %.2f Hz, %u x %u per eye, focus %u x %u\n", qvfr::modern::DisplayHz(), w, h, fw, fh);

    ComPtr<IDXGIFactory1> factory;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d;
        adapter->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
        adapter.Reset();
    }
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> c;
    if (!adapter || FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                                             D3D11_SDK_VERSION, &dev, nullptr, &c)))
        return Fail("no device", 0);

    auto texture = [&](UINT tw, UINT th, DXGI_FORMAT f, UINT bind) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = tw, d.Height = th, d.MipLevels = d.ArraySize = 1, d.Format = f, d.SampleDesc.Count = 1, d.BindFlags = bind;
        ComPtr<ID3D11Texture2D> t;
        dev->CreateTexture2D(&d, nullptr, &t);
        return t;
    };
    auto target = [&](ID3D11Texture2D* t, DXGI_FORMAT f) {
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        d.Format = f, d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11RenderTargetView> v;
        dev->CreateRenderTargetView(t, &d, &v);
        return v;
    };
    auto shader = [&](const char* entry, const char* model) {
        ComPtr<ID3DBlob> b, e;
        if (FAILED(D3DCompile(kShaders, sizeof(kShaders) - 1, nullptr, nullptr, nullptr, entry, model, 0, 0, &b, &e)))
            printf("%s\n", e ? (const char*)e->GetBufferPointer() : entry);
        return b;
    };
    constexpr UINT kBoth = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    const ComPtr<ID3DBlob> vsb = shader("VS", "vs_5_0"), loadb = shader("Load", "ps_5_0"), barsb = shader("Bars", "ps_5_0");
    if (!vsb || !loadb || !barsb) return 1;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> load, bars;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(loadb->GetBufferPointer(), loadb->GetBufferSize(), nullptr, &load);
    dev->CreatePixelShader(barsb->GetBufferPointer(), barsb->GetBufferSize(), nullptr, &bars);
    const auto loadTex = texture(1024, 1024, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_RENDER_TARGET);
    const auto loadRtv = target(loadTex.Get(), DXGI_FORMAT_R32_FLOAT);
    const auto outer = texture(w, h, DXGI_FORMAT_R8G8B8A8_TYPELESS, kBoth), focus = texture(fw, fh, DXGI_FORMAT_R8G8B8A8_TYPELESS, kBoth);
    const auto outerRtv = target(outer.Get(), DXGI_FORMAT_R8G8B8A8_UNORM), focusRtv = target(focus.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
    const auto depth = texture(w, h, DXGI_FORMAT_R32_FLOAT, kBoth);
    ComPtr<ID3D11Texture2D> motion[2] = {texture(w, h, DXGI_FORMAT_R16G16_FLOAT, kBoth), texture(fw, fh, DXGI_FORMAT_R16G16_FLOAT, kBoth)};
    constexpr float kStep = 16, kFarM = 1000;
    const float far50[4] = {50 / kFarM};
    c->ClearRenderTargetView(target(depth.Get(), DXGI_FORMAT_R32_FLOAT).Get(), far50);
    for (int i = 0; i < 2; ++i) {
        const UINT tw = i ? fw : w, th = i ? fh : h;
        const std::vector<uint32_t> v((size_t)tw * th, Half(kStep / (float)tw));
        c->UpdateSubresource(motion[i].Get(), 0, nullptr, v.data(), tw * 4, 0);
    }
    const D3D11_BUFFER_DESC bd{16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    ComPtr<ID3D11Buffer> cb;
    dev->CreateBuffer(&bd, nullptr, &cb);
    auto draw = [&](ID3D11RenderTargetView* to, UINT tw, UINT th, ID3D11PixelShader* ps, int times) {
        const D3D11_VIEWPORT vp{0, 0, (float)tw, (float)th, 0, 1};
        c->RSSetViewports(1, &vp);
        c->OMSetRenderTargets(1, &to, nullptr);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(vs.Get(), nullptr, 0);
        c->PSSetShader(ps, nullptr, 0);
        c->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        for (int i = 0; i < times; ++i) {
            c->Draw(3, 0);
            if (i % 16 == 15) c->Flush();
        }
        c->OMSetRenderTargets(0, nullptr, nullptr);
    };
    Timer timers[8];
    for (Timer& t : timers) t.Make(dev.Get());
    auto begin = [&](Timer& t) { c->Begin(t.span.Get()), c->End(t.a.Get()); };
    auto end = [&](Timer& t) { c->End(t.b.Get()), c->End(t.span.Get()), t.used = true; };
    double perDraw = 1e9;
    draw(loadRtv.Get(), 1024, 1024, load.Get(), 20);
    for (int i = 0; i < 10; ++i) {
        begin(timers[0]);
        draw(loadRtv.Get(), 1024, 1024, load.Get(), 40);
        end(timers[0]);
        perDraw = std::min(perDraw, timers[0].Read(c.Get()) / 40);
    }

    auto setMode = [](const std::string& m) {
        qvfr::EditCfg([&](qvfr::Config& k) {
            k.framegenMode = m == "auto" ? qvfr::FramegenMode::Auto : m == "2x" ? qvfr::FramegenMode::TwoX : qvfr::FramegenMode::Off;
            k.quadMode = qvfr::QuadMode::Quad;
        });
    };

    // A menu as AMS2 has it: an overlay with a texture of the game's device, and WaitGetPoses without Submit, before the
    // first frame. SteamVR copies every texture on the device of the first one it gets.
    auto* overlay = (vr::IVROverlay*)((void* (*)(const char*, vr::EVRInitError*))getGeneric)(vr::IVROverlay_Version, &ie);
    vr::VROverlayHandle_t hud = 0;
    if (!overlay || overlay->CreateOverlay("qvfr.framegen.test", "Frame generation test", &hud)) return Fail("no overlay", 0);
    overlay->SetOverlayWidthInMeters(hud, 0.5f);
    const vr::HmdMatrix34_t ahead{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -1.5f}}};
    overlay->SetOverlayTransformTrackedDeviceRelative(hud, vr::k_unTrackedDeviceIndex_Hmd, &ahead);
    const auto hudTex = texture(512, 256, DXGI_FORMAT_R8G8B8A8_UNORM, kBoth);
    const auto hudRtv = target(hudTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
    auto showHud = [&] {
        const float colour[4] = {0.1f, 0.3f, 0.1f, 1};
        c->ClearRenderTargetView(hudRtv.Get(), colour);
        const vr::Texture_t t{hudTex.Get(), vr::API_DirectX, vr::ColorSpace_Gamma};
        vr::EVROverlayError oe{};
        // QVFR_TEST_OVERLAY_DIRECT=1: the overlay as without the presenter's copy (the failure it prevents).
        static const bool direct = GetEnvironmentVariableA("QVFR_TEST_OVERLAY_DIRECT", nullptr, 0) > 0;
        if (direct || !fg::ovr::OverlayTexture(overlay, hud, &t, oe)) oe = overlay->SetOverlayTexture(hud, &t);
        return oe;
    };
    setMode(argv[3]);
    int overlayErrors = 0;
    for (const double menu = Seconds() + 3; Seconds() < menu;) {
        vr::TrackedDevicePose_t render[vr::k_unMaxTrackedDeviceCount]{};
        vr::EVRCompositorError err{};
        if (!fg::ovr::WaitGetPoses(render, vr::k_unMaxTrackedDeviceCount, nullptr, 0, err))
            qvfr::modern::WaitPoses(render, vr::k_unMaxTrackedDeviceCount);
        overlayErrors += showHud() != vr::VROverlayError_None;
        if (!overlayErrors) overlay->ShowOverlay(hud);
        g_lastFrame = Seconds();
    }
    printf("menu: 3 s of an overlay without frames, overlay errors %d\n", overlayErrors);

    FILE* f = nullptr;
    fopen_s(&f, argv[1], "w");
    if (!f) return Fail("no file", 0);
    fprintf(f, "name,cpu,gpu,from,to,game,shown,presents,reprojected,dropped,frame_ms,gpu_ms\n");
    const double seconds = atof(argv[2]);
    float shift = 0;
    int at = 0, errors = 0;
    for (int a = 3; a + 2 < argc; a += 3) {
        const double cpu = atof(argv[a + 1]), gpuMs = atof(argv[a + 2]);
        setMode(argv[a]);
        const double settled = Seconds() + 2;
        double from = 0, gpuSum = 0, needSum = 0;
        int gpuCount = 0, frames = 0;
        uint64_t game0 = 0, shown0 = 0, game1 = 0, shown1 = 0;
        qvfr::modern::Cumulative c0{}, c1{};
        while (Seconds() < settled + seconds) {
            if (!from && Seconds() >= settled) {
                from = Seconds();
                fg::Totals(game0, shown0);
                qvfr::modern::GetCumulative(c0);
                gpuSum = needSum = 0;
                gpuCount = frames = 0;
            }
            // The proxy's WaitGetPoses.
            vr::TrackedDevicePose_t render[vr::k_unMaxTrackedDeviceCount]{};
            vr::EVRCompositorError err{};
            in::Request(in::kGenerator, fg::WantsInputs());
            const bool generated = fg::ovr::WaitGetPoses(render, vr::k_unMaxTrackedDeviceCount, nullptr, 0, err);
            if (generated) fg::ovr::NotePoses(render, vr::k_unMaxTrackedDeviceCount, nullptr, 0);
            else qvfr::modern::WaitPoses(render, vr::k_unMaxTrackedDeviceCount);
            // What the proxy itself asks SteamVR in every frame (frame.cpp), against the presenter's calls.
            qvfr::modern::FrameTiming rows[16];
            qvfr::modern::GetFrameTimings(rows, 16);
            qvfr::modern::Cumulative cum;
            qvfr::modern::GetCumulative(cum);
            const double start = qvfr::NowMs();
            in::BeginFrame();
            Spin(cpu);
            shift += kStep;
            Timer& timer = timers[at++ % 8];
            if (timer.used) gpuSum += timer.Read(c.Get()), ++gpuCount;
            begin(timer);
            draw(loadRtv.Get(), 1024, 1024, load.Get(), (int)(gpuMs / perDraw + 0.5));
            for (int e = 0; e < 2; ++e) {
                const float whole[4] = {shift}, part[4] = {shift, (float)fx};
                c->UpdateSubresource(cb.Get(), 0, nullptr, whole, 0, 0);
                draw(outerRtv.Get(), w, h, bars.Get(), 1);
                c->UpdateSubresource(cb.Get(), 0, nullptr, part, 0, 0);
                draw(focusRtv.Get(), fw, fh, bars.Get(), 1);
                if (in::Wanted())
                    for (int k = 0; k < 2; ++k) {
                        in::Source s;
                        s.motion = motion[k].Get();
                        s.depth = depth.Get();
                        s.width = k ? fw : w;
                        s.height = k ? fh : h;
                        s.farM = kFarM;
                        errors += !in::Make(c.Get(), 2 * k + e, s);
                    }
                qvfr::gpu::OnSubmitTexture(outer.Get());
                qvfr::compose::Layout l;
                l.gridW = l.outerW = w, l.gridH = l.outerH = h;
                l.focusTexW = l.focusW = fw, l.focusTexH = l.focusH = fh;
                l.x0 = fx, l.y0 = fy;
                ID3D11Texture2D* eye = qvfr::compose::Draw(c.Get(), e, outer.Get(), focus.Get(), l);
                if (!eye) {
                    ++errors;
                    continue;
                }
                if (e) end(timer);
                if (e) in::EndFrame(false);
                // The proxy's Submit.
                const vr::Texture_t t{eye, vr::API_DirectX, vr::ColorSpace_Auto};
                if (!fg::ovr::Submit((vr::EVREye)e, &t, nullptr, err))
                    err = (vr::EVRCompositorError)qvfr::modern::SubmitEye(e, eye, vr::ColorSpace_Auto, nullptr, nullptr);
                errors += err != vr::VRCompositorError_None;
            }
            errors += showHud() != vr::VROverlayError_None;
            fg::NoteGpuMs(gpuCount ? gpuSum / gpuCount : gpuMs);
            g_lastFrame = Seconds();
            needSum += qvfr::NowMs() - start;
            ++frames;
        }
        fg::Totals(game1, shown1);
        qvfr::modern::GetCumulative(c1);
        const double to = Seconds(), sec = to - from;
        const double game = (double)(game1 - game0), shown = (double)(shown1 - shown0);
        const unsigned presents = c1.framePresents - c0.framePresents, reprojected = c1.reprojectedFrames - c0.reprojectedFrames,
                       dropped = c1.droppedFrames - c0.droppedFrames;
        fprintf(f, "%s,%.1f,%.1f,%.6f,%.6f,%.0f,%.0f,%u,%u,%u,%.2f,%.2f\n", argv[a], cpu, gpuMs, from, to, game, shown,
                presents, reprojected, dropped, frames ? needSum / frames : 0, gpuCount ? gpuSum / gpuCount : 0);
        printf("%-4s %4.1f + %4.1f ms (GPU measured %4.1f): the game %.1f/s, new pictures sent %.1f/s; SteamVR: %.1f "
               "presents/s, %.1f reprojected/s, %u dropped; calls that failed %d\n",
               argv[a], cpu, gpuMs, gpuCount ? gpuSum / gpuCount : 0, frames / sec, shown / sec, presents / sec,
               reprojected / sec, dropped, errors);
        fflush(f);
        fflush(stdout);
    }
    fclose(f);
    fg::ovr::Shutdown();
    overlay->DestroyOverlay(hud);
    in::Request(in::kGenerator, false);
    qvfr::compose::Release();
    qvfr::gpu::Release();
    qvfr::modern::Shutdown();
    shutdown();
    return errors ? 1 : 0;
}
