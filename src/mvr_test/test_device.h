// A plain D3D11 device on the first adapter of one vendor, for the tests that run on NVIDIA and AMD cards.
#pragma once

#include <windows.h>
#include <d3d11_3.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdio>

constexpr UINT kVendorNvidia = 0x10DE, kVendorAmd = 0x1002;

struct TestDevice {
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    bool anyShaderSlice = false;  // the vertex shader may write SV_RenderTargetArrayIndex and SV_ViewportArrayIndex
};

// False without an adapter of the vendor.
inline bool OpenTestDevice(TestDevice& d, UINT vendor, bool debug, bool print = false) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> a;
        if (factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) return false;
        DXGI_ADAPTER_DESC1 desc = {};
        a->GetDesc1(&desc);
        if (desc.VendorId != vendor) continue;
        const D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        const HRESULT hr = D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                             debug ? D3D11_CREATE_DEVICE_DEBUG : 0, fl, 2, D3D11_SDK_VERSION, &d.dev,
                                             nullptr, &d.ctx);
        if (FAILED(hr)) return printf("D3D11CreateDevice: 0x%08lX\n", static_cast<unsigned long>(hr)), false;
        D3D11_FEATURE_DATA_D3D11_OPTIONS3 o = {};
        if (SUCCEEDED(d.dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS3, &o, sizeof(o))))
            d.anyShaderSlice = o.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer != FALSE;
        if (print)
            printf("%ls: slice and viewport from the vertex shader %s\n", desc.Description,
                   d.anyShaderSlice ? "yes" : "NO");
        return true;
    }
}
