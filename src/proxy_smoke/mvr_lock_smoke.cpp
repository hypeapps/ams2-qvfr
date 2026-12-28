// --mvr-lock: the MVR pass's view switch (mvr_pass.cpp) with Direct3D's multithread protection on, while a second thread
// maps a buffer on the same context, as another program in the game may do. NVAPI does not take Direct3D's lock by
// itself: without it the driver hangs or crashes within a few frames. NVIDIA with Multi-View Rendering only; run it with
// no other test beside it. A frame that takes 10 s counts as a hang and ends the process with code 3.
#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

#include "mvr_pass.h"
#include "mvr_vs.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr int kFrames = 1500, kDraws = 200;
constexpr int kHangMs = 10000;

const char kHlsl[] =
    "float4 VS(uint i : SV_VertexID) : SV_Position { return float4(i == 2 ? 3 : -1, i == 1 ? 3 : -1, 0, 1); }"
    "float4 PS() : SV_Target { return 1; }";

double NsPerSwitch(ID3D11DeviceContext* ctx) {
    constexpr int kSwitches = 100000;
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    for (int i = 0; i < kSwitches; ++i) qvfr::mvrpass::TestViews(ctx, i & 1 ? 1 : 2);
    QueryPerformanceCounter(&b);
    return (b.QuadPart - a.QuadPart) * 1e9 / f.QuadPart / kSwitches;
}

}  // namespace

int RunMvrLock() {
    setvbuf(stdout, nullptr, _IONBF, 0);  // a crash in the driver must not take the lines before it along
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11Multithread> mt;
    // Without the debug layer, which has a lock of its own.
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                 nullptr, &ctx)) ||
        FAILED(ctx.As(&mt))) {
        printf("MVR lock: FAIL (no device)\n");
        return 1;
    }
    if (!qvfr::mvrvs::TestInstall(dev.Get())) {  // DeviceApi answers only after it
        printf("MVR lock: FAIL (the vertex shader hook could not be installed)\n");
        return 1;
    }
    qvfr::mvrvs::TestSetEnabled(false);
    if (qvfr::mvrvs::DeviceApi(dev.Get()) != qvfr::mvrvs::Api::Nvapi) {
        printf("MVR lock: no NVIDIA Multi-View Rendering on this GPU: SKIPPED\n");
        return 0;
    }
    const CD3D11_TEXTURE2D_DESC td(DXGI_FORMAT_R8G8B8A8_UNORM, 1024, 1024, 2, 1, D3D11_BIND_RENDER_TARGET);
    const CD3D11_BUFFER_DESC bd(65536, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
    ComPtr<ID3DBlob> v, p;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Texture2D> target;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, nullptr, nullptr, nullptr, "VS", "vs_5_0", 0, 0, &v, nullptr)) ||
        FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, nullptr, nullptr, nullptr, "PS", "ps_5_0", 0, 0, &p, nullptr)) ||
        FAILED(dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs)) ||
        FAILED(dev->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps)) ||
        FAILED(dev->CreateTexture2D(&td, nullptr, &target)) ||
        FAILED(dev->CreateRenderTargetView(target.Get(), nullptr, &rtv)) ||
        !qvfr::mvrpass::TestViews(ctx.Get(), 2) || !qvfr::mvrpass::TestViews(ctx.Get(), 1)) {
        printf("MVR lock: FAIL (setup)\n");
        return 1;
    }

    NsPerSwitch(ctx.Get());
    const double off = NsPerSwitch(ctx.Get());
    mt->SetMultithreadProtected(TRUE);
    const double on = NsPerSwitch(ctx.Get());
    printf("  a view switch: %.1f ns, with the protection %.1f ns\n", off, on);

    std::atomic<int> frame{0}, maps{0};
    std::atomic<bool> stop{false};
    std::thread watch([&] {
        int last = -1;
        ULONGLONG since = GetTickCount64();
        while (!stop) {
            Sleep(50);
            const int now = frame;
            if (now != last) {
                last = now;
                since = GetTickCount64();
            }
            if (GetTickCount64() - since < kHangMs) continue;
            printf("MVR lock: FAIL (hang in frame %d, %d maps of the second thread)\n", now, maps.load());
            TerminateProcess(GetCurrentProcess(), 3);  // ExitProcess would wait for the driver
        }
    });
    std::thread other([&] {
        while (!stop) {
            ComPtr<ID3D11Buffer> b;
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(dev->CreateBuffer(&bd, nullptr, &b)) ||
                FAILED(ctx->Map(b.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
                continue;
            memset(m.pData, 1, 4096);
            ctx->Unmap(b.Get(), 0);
            ++maps;
        }
    });
    const D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
    ComPtr<ID3D11Query> done[3];
    bool ok = true;
    for (auto& q : done) ok = ok && SUCCEEDED(dev->CreateQuery(&qd, &q));
    const D3D11_VIEWPORT vp{0, 0, 1024, 1024, 0, 1};
    for (; ok && frame < kFrames; ++frame) {
        ctx->RSSetViewports(1, &vp);
        ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps.Get(), nullptr, 0);
        for (int i = 0; ok && i < kDraws; ++i) {
            ok = qvfr::mvrpass::TestViews(ctx.Get(), 2);
            ctx->Draw(3, 0);
            ok = qvfr::mvrpass::TestViews(ctx.Get(), 1) && ok;
            ctx->Draw(3, 0);
        }
        // At most three frames ahead of the graphics card.
        ID3D11Query* const q = done[frame % 3].Get();
        BOOL ready = FALSE;
        if (frame >= 3)
            while (ctx->GetData(q, &ready, sizeof(ready), 0) == S_FALSE) SwitchToThread();
        ctx->End(q);
    }
    stop = true;
    other.join();
    watch.join();
    const HRESULT lost = dev->GetDeviceRemovedReason();
    ok = ok && lost == S_OK && maps > kFrames;
    printf("MVR lock: %s (%d frames, %d maps of the second thread, device 0x%08lX)\n", ok ? "OK" : "FAIL", frame.load(),
           maps.load(), (unsigned long)lost);
    return ok ? 0 : 1;
}
