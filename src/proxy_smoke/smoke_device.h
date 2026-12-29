// The D3D11 device of the MVR module tests: the default adapter, or with --instancing the first one of a vendor.
#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdio>

#include "context_hooks.h"
#include "mvr_vs.h"

extern const char* g_smokePart;  // --part: which part of a test ("": all)
extern bool g_smokeFourInstances;  // --four-instances: --four-views with mvr_four_mvr off
extern bool g_smokeInstancing;  // --instancing nvidia|amd: the views by instancing
extern UINT g_smokeVendor;      // ... on this vendor's card (0: the default adapter)

// --protect: a module test runs with Direct3D's multithread protection on, turned on after its hooks were installed.
// Without the debug layer, whose context has functions of its own that stay the same.
extern bool g_smokeProtect;
bool SmokeProtect(ID3D11DeviceContext* ctx);  // context_hooks_smoke.cpp; false: the hooks do not follow

// How that card must draw the two views.
inline qvfr::mvrvs::Api SmokeApi() {
    return g_smokeInstancing ? qvfr::mvrvs::Api::Instanced : qvfr::mvrvs::Api::Nvapi;
}

// With the debug layer when it is installed (`debugLayer`).
inline bool OpenSmokeDevice(Microsoft::WRL::ComPtr<ID3D11Device>& dev, Microsoft::WRL::ComPtr<ID3D11DeviceContext>& ctx,
                            bool& debugLayer) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IDXGIAdapter1> pick;
    if (g_smokeVendor) {
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
        ComPtr<IDXGIAdapter1> a;
        for (UINT i = 0; !pick && factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            if (d.VendorId != g_smokeVendor) continue;
            printf("Device: %ls\n", d.Description);
            pick = a;
        }
        if (!pick) {
            printf("No graphics card of this vendor\n");
            return false;
        }
    }
    const D3D_DRIVER_TYPE type = pick ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
    for (const UINT flags : {(UINT)D3D11_CREATE_DEVICE_DEBUG, 0u}) {
        debugLayer = flags != 0;
        if (debugLayer && g_smokeProtect) continue;
        if (SUCCEEDED(D3D11CreateDevice(pick.Get(), type, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr,
                                        &ctx)))
            return true;
    }
    printf("D3D11CreateDevice failed\n");
    return false;
}
