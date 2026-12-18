// --framegen-headset <openxr_loader.dll> <out.csv> <seconds>[@<width>x<height>] {off|2x|auto <ms of CPU> <ms of GPU>}...: frame generation on
// the headset's own OpenXR runtime, without the game. A made-up game of so many ms of CPU and then of GPU work a frame,
// handed over at the frame's end as AMS2 does, with bars that pass by, at the size the runtime asks for; framegen.cpp with
// its presenter, warp and optical flow does the rest. One line per step: what the game managed and what went out. How
// often the headset showed each frame only the runtime knows (SteamVR: IVRCompositor::GetFrameTimings of another process).
#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>
#ifndef XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D11
#endif
#ifndef XR_NO_PROTOTYPES
#define XR_NO_PROTOTYPES
#endif
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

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
#include "../render/gpu.h"

namespace {

using Microsoft::WRL::ComPtr;
namespace fg = qvfr::framegen;
namespace in = qvfr::fginputs;

#define FUNCTIONS(X)                                                                                                    \
    X(xrGetSystem) X(xrGetSystemProperties) X(xrCreateSession) X(xrDestroySession) X(xrBeginSession) X(xrEndSession)     \
    X(xrPollEvent) X(xrWaitFrame) X(xrBeginFrame) X(xrEndFrame) X(xrLocateViews) X(xrCreateReferenceSpace)               \
    X(xrDestroySpace) X(xrCreateSwapchain) X(xrDestroySwapchain) X(xrEnumerateSwapchainImages) X(xrAcquireSwapchainImage) \
    X(xrWaitSwapchainImage) X(xrReleaseSwapchainImage) X(xrGetD3D11GraphicsRequirementsKHR) X(xrRequestExitSession)     \
    X(xrDestroyInstance) X(xrEnumerateViewConfigurationViews) X(xrGetInstanceProperties)
#define X(n) PFN_##n n = nullptr;
FUNCTIONS(X)
#undef X

const char kShaders[] = R"(
cbuffer C : register(b0) { float4 k; };  // the bars' shift, the target's left edge in the eye, the load's loops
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
// 16-bit float of a small number.
uint16_t Half(float f) {
    if (f == 0) return 0;
    int e = 0;
    const float m = std::frexp(std::fabs(f), &e);
    return (uint16_t)((f < 0 ? 0x8000 : 0) | std::max(0, e + 14) << 10 | (int)((m * 2 - 1) * 1024));
}

// A headset nobody wears is asked to draw nothing: the test draws all the same.
int g_notVisible = 0;
XrResult XRAPI_CALL WaitVisible(XrSession s, const XrFrameWaitInfo* i, XrFrameState* st) {
    const XrResult r = xrWaitFrame(s, i, st);
    g_notVisible += XR_SUCCEEDED(r) && !st->shouldRender;
    st->shouldRender = XR_TRUE;
    return r;
}

struct Timer {  // the GPU time between Begin and End, read a few frames later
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

}  // namespace

int RunFramegenHeadset(int argc, char** argv) {
    if (argc < 6) return Fail("loader.dll out.csv seconds {off|2x|auto cpu gpu}...", argc);
    const HMODULE dll = LoadLibraryA(argv[0]);
    const auto gipa = dll ? (PFN_xrGetInstanceProcAddr)GetProcAddress(dll, "xrGetInstanceProcAddr") : nullptr;
    if (!gipa) return Fail("no OpenXR loader", (int)GetLastError());
    PFN_xrCreateInstance createInstance = nullptr;
    gipa(XR_NULL_HANDLE, "xrCreateInstance", (PFN_xrVoidFunction*)&createInstance);
    const char* exts[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME};
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(ci.applicationInfo.applicationName, "frame generation test");
    ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 34);
    ci.enabledExtensionCount = 1;
    ci.enabledExtensionNames = exts;
    XrInstance inst = XR_NULL_HANDLE;
    XrResult r = createInstance(&ci, &inst);
    if (XR_FAILED(r)) return Fail("xrCreateInstance", r);
#define X(n) gipa(inst, #n, (PFN_xrVoidFunction*)&n);
    FUNCTIONS(X)
#undef X
    XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
    xrGetInstanceProperties(inst, &ip);
    XrSystemGetInfo sg{XR_TYPE_SYSTEM_GET_INFO};
    sg.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId sys{};
    r = xrGetSystem(inst, &sg, &sys);
    if (XR_FAILED(r)) return Fail("xrGetSystem", r);
    XrViewConfigurationView vc[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    uint32_t n = 0;
    xrEnumerateViewConfigurationViews(inst, sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n, vc);
    UINT w = vc[0].recommendedImageRectWidth / 8 * 8, h = vc[0].recommendedImageRectHeight / 8 * 8;
    if (const char* size = strchr(argv[2], '@')) sscanf_s(size, "@%ux%u", &w, &h);
    const UINT fw = w * 2 / 5 / 8 * 8, fh = h * 2 / 5 / 8 * 8, fx = (w - fw) / 2, fy = (h - fh) / 2;
    printf("%s, %u x %u per eye, focus %u x %u\n", ip.runtimeName, w, h, fw, fh);

    XrGraphicsRequirementsD3D11KHR need{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
    xrGetD3D11GraphicsRequirementsKHR(inst, sys, &need);
    ComPtr<IDXGIFactory1> factory;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d;
        adapter->GetDesc1(&d);
        if (!memcmp(&d.AdapterLuid, &need.adapterLuid, sizeof(LUID))) break;
        adapter.Reset();
    }
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> c;
    if (!adapter || FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                                             D3D11_SDK_VERSION, &dev, nullptr, &c)))
        return Fail("no device", 0);

    // The game's things.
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
    constexpr float kStep = 16, kFarM = 1000;  // pixels per frame of the game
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

    // The session, as the layer makes it.
    auto setMode = [](const std::string& m) {
        qvfr::EditCfg([&](qvfr::Config& k) {
            k.framegenMode = m == "auto" ? qvfr::FramegenMode::Auto : m == "2x" ? qvfr::FramegenMode::TwoX : qvfr::FramegenMode::Off;
            k.quadMode = qvfr::QuadMode::Quad;
        });
    };
    setMode("2x");
    fg::SetApi({WaitVisible, xrBeginFrame, xrEndFrame, xrEnumerateSwapchainImages, xrAcquireSwapchainImage,
                xrWaitSwapchainImage, xrReleaseSwapchainImage, xrCreateSession, xrCreateSwapchain, xrDestroySwapchain,
                xrDestroySpace, xrLocateViews});
    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    binding.device = dev.Get();
    XrSessionCreateInfo sc{XR_TYPE_SESSION_CREATE_INFO};
    sc.next = &binding;
    sc.systemId = sys;
    XrSession session = XR_NULL_HANDLE;
    r = fg::CreateSession(inst, &sc, &session, nullptr);
    if (XR_FAILED(r)) return Fail("xrCreateSession", r);
    if (!fg::Owns(session)) return Fail("the session is not on a device of its own (see the log)", 0);
    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation.w = 1;
    XrSpace space = XR_NULL_HANDLE;
    xrCreateReferenceSpace(session, &rs, &space);
    bool running = false;
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    auto poll = [&] {
        for (;;) {
            XrEventDataBuffer e{XR_TYPE_EVENT_DATA_BUFFER};
            if (xrPollEvent(inst, &e) != XR_SUCCESS) return;
            if (e.type != XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) continue;
            state = reinterpret_cast<XrEventDataSessionStateChanged*>(&e)->state;
            if (state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo b{XR_TYPE_SESSION_BEGIN_INFO};
                b.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                running = XR_SUCCEEDED(xrBeginSession(session, &b));
                if (running) fg::SessionBegun(session);
            } else if (state == XR_SESSION_STATE_STOPPING) {
                fg::SessionEnding(session);
                xrEndSession(session);
                running = false;
            }
        }
    };
    for (const double t0 = Seconds(); !running && Seconds() - t0 < 15;) poll(), Sleep(10);
    if (!running) return Fail("the session does not start, state", (int)state);
    XrSwapchain chain[2];
    std::vector<XrSwapchainImageD3D11KHR> images[2];
    for (int e = 0; e < 2; ++e) {
        XrSwapchainCreateInfo s{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        s.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        s.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        s.sampleCount = s.faceCount = s.arraySize = s.mipCount = 1;
        s.width = w;
        s.height = h;
        fg::CreateSwapchain(session, &s, &chain[e], r);
        if (XR_FAILED(r)) return Fail("xrCreateSwapchain", r);
        fg::EnumerateImages(chain[e], 0, &n, nullptr, r);
        images[e].resize(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        fg::EnumerateImages(chain[e], n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(images[e].data()), r);
    }

    FILE* f = nullptr;
    fopen_s(&f, argv[1], "w");
    if (!f) return Fail("no file", 0);
    fprintf(f, "name,cpu,gpu,from,to,real,inserted,missed,moved,end_ms,begin_ms,owed_ms,wait_ms,frame_ms,gpu_ms,period_ms\n");
    const double seconds = atof(argv[2]);
    float shift = 0;
    int at = 0, errors = 0;
    XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    for (int a = 3; a + 2 < argc && running; a += 3) {
        const double cpu = atof(argv[a + 1]), gpuMs = atof(argv[a + 2]);
        setMode(argv[a]);
        const double settled = Seconds() + 2;
        double from = 0, gpuSum = 0, needSum = 0;
        int gpuCount = 0, frames = 0;
        uint64_t game0 = 0, shown0 = 0, game1 = 0, shown1 = 0;
        while (running && Seconds() < settled + seconds) {
            poll();
            if (!from && Seconds() >= settled) {
                from = Seconds();
                fg::Totals(game0, shown0);
                gpuSum = needSum = 0;
                gpuCount = frames = g_notVisible = 0;
            }
            XrFrameState st{XR_TYPE_FRAME_STATE};
            r = fg::Wait(session, nullptr, &st);
            if (XR_FAILED(r)) return Fail("xrWaitFrame", r);
            const double start = qvfr::NowMs();
            XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
            li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            li.displayTime = st.predictedDisplayTime;
            li.space = space;
            XrViewState vst{XR_TYPE_VIEW_STATE};
            XrView v[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
            xrLocateViews(session, &li, &vst, 2, &n, v);
            in::Request(in::kGenerator, fg::WantsInputs());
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
                if (e) in::EndFrame(false);
                uint32_t i = 0;
                fg::Acquire(chain[e], &i, r);
                fg::WaitImage(chain[e], r);
                if (eye) c->CopyResource(images[e][i].texture, eye);
                else ++errors;
                fg::Release(chain[e], r);
                pv[e].pose = v[e].pose;
                if (!pv[e].pose.orientation.w && !pv[e].pose.orientation.x) pv[e].pose.orientation.w = 1;
                pv[e].fov = v[e].fov;
                pv[e].subImage = {chain[e], {{0, 0}, {(int32_t)w, (int32_t)h}}, 0};
            }
            end(timer);
            XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
            layer.space = space;
            layer.viewCount = 2;
            layer.views = pv;
            const XrCompositionLayerBaseHeader* layers[] = {reinterpret_cast<const XrCompositionLayerBaseHeader*>(&layer)};
            XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
            info.displayTime = st.predictedDisplayTime;
            info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            info.layerCount = 1;
            info.layers = layers;
            fg::NoteGpuMs(gpuCount ? gpuSum / gpuCount : gpuMs);
            errors += XR_FAILED(fg::End(session, &info, st.shouldRender == XR_TRUE));
            needSum += qvfr::NowMs() - start;
            ++frames;
        }
        fg::Totals(game1, shown1);
        const double to = Seconds(), sec = to - from;
        const double game = (double)(game1 - game0), shown = (double)(shown1 - shown0);
        fprintf(f, "%s,%.1f,%.1f,%.6f,%.6f,%.0f,%.0f,0,0,0,0,0,0,%.2f,%.2f,0\n", argv[a], cpu, gpuMs, from, to, game,
                shown - game, frames ? needSum / frames : 0, gpuCount ? gpuSum / gpuCount : 0);
        printf("%-4s %4.1f + %4.1f ms (GPU measured %4.1f): the game %.1f/s, new pictures sent %.1f/s%s; calls that failed %d\n",
               argv[a], cpu, gpuMs, gpuCount ? gpuSum / gpuCount : 0, game / sec, shown / sec,
               g_notVisible ? " (the headset is not worn)" : "", errors);
        fflush(f);
        fflush(stdout);
    }
    fclose(f);
    fg::SessionEnding(session);
    fg::SessionGone();
    xrRequestExitSession(session);
    Sleep(100);
    poll();
    xrDestroySession(session);
    fg::SessionReleased();
    xrDestroyInstance(inst);
    in::Request(in::kGenerator, false);
    qvfr::compose::Release();
    qvfr::gpu::Release();
    return errors ? 1 : 0;
}
