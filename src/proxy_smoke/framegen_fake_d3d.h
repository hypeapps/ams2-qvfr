// A fake OpenXR runtime with swapchains for the frame generation tests (framegen_picture_smoke.cpp, xr_smoke.cpp): the
// frame loop of framegen_fake.h, images on the device the session was made with, and every frame taken read back. It
// counts the swapchain calls out of order. Any thread.
#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#ifndef XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D11
#endif
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <mutex>
#include <vector>

#include "framegen_fake.h"

struct FakeXr {
    template <class T>
    using ComPtr = Microsoft::WRL::ComPtr<T>;
    struct Chain {
        XrSwapchain h = XR_NULL_HANDLE;
        std::vector<ComPtr<ID3D11Texture2D>> images;
        uint32_t next = 0;
        int acquired = -1, last = -1;  // last: the most recently released image
        bool waited = false;
    };
    struct Frame {
        XrTime time = 0;
        uint32_t layers = 0;
        XrPosef pose[2] = {};
        std::vector<uint8_t> eye[2];  // the red channel
    };

    explicit FakeXr(int64_t period) : frames(period) {}
    FakeFrames frames;
    std::mutex m;  // everything below
    std::vector<Chain> chains;
    std::vector<Frame> shown;
    std::vector<XrSpace> goneSpaces;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    uint64_t nextHandle = 0x1000;
    int chainErrors = 0;      // swapchain calls out of order, or a frame with an image that is not there
    int sessions = 0, made = 0, destroyed = 0, acquires = 0;
    ULONG leftRefs = 0;       // the most references left on an image of a destroyed swapchain
    int timeouts = 0, failEnds = 0, failWaits = 0, failCreates = 0;
    int collisions = 0;       // swapchains asked for while the runtime's own thread was busy (FakeFrames::Busy)

    Chain* Of(XrSwapchain h) {
        for (Chain& c : chains)
            if (c.h == h) return &c;
        ++chainErrors;
        return nullptr;
    }
    size_t Shown() {
        std::lock_guard lock(m);
        return shown.size();
    }
    XrResult CreateSession(const XrSessionCreateInfo* info, XrSession* s) {
        std::lock_guard lock(m);
        auto* b = reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(info->next);
        if (!b || b->type != XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) return XR_ERROR_GRAPHICS_DEVICE_INVALID;
        dev = b->device;
        dev->GetImmediateContext(&ctx);
        *s = (XrSession)(uintptr_t)nextHandle++;
        ++sessions;
        return XR_SUCCESS;
    }
    void DestroySession() {
        std::lock_guard lock(m);
        chains.clear();
        if (ctx) ctx->ClearState(), ctx->Flush();
        ctx.Reset();
        dev.Reset();
    }
    XrResult Wait(XrFrameState* st) {
        {
            std::lock_guard lock(m);
            if (failWaits > 0) {
                --failWaits;
                return XR_ERROR_SESSION_LOST;
            }
        }
        return frames.Wait(st);
    }
    XrResult End(const XrFrameEndInfo* info) {
        const XrResult r = frames.End(info);
        std::lock_guard lock(m);
        if (XR_SUCCEEDED(r) && failEnds > 0) {
            --failEnds;
            return XR_ERROR_LAYER_INVALID;
        }
        if (XR_FAILED(r)) return r;
        Frame f;
        f.time = info->displayTime;
        f.layers = info->layerCount;
        for (uint32_t i = 0; i < info->layerCount; ++i) {
            if (info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_QUAD)
                Image(reinterpret_cast<const XrCompositionLayerQuad*>(info->layers[i])->subImage.swapchain);
            if (info->layers[i]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
            auto p = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i]);
            for (int e = 0; e < 2; ++e) {
                f.pose[e] = p->views[e].pose;
                if (ID3D11Texture2D* t = Image(p->views[e].subImage.swapchain)) Read(t, f.eye[e]);
            }
        }
        shown.push_back(std::move(f));
        return r;
    }
    XrResult CreateSwapchain(const XrSwapchainCreateInfo* info, XrSwapchain* h) {
        const bool busy = frames.Busy();
        std::lock_guard lock(m);
        if (busy) {
            ++collisions;
            return XR_ERROR_RUNTIME_FAILURE;
        }
        if (failCreates > 0) {
            --failCreates;
            return XR_ERROR_RUNTIME_FAILURE;
        }
        Chain c;
        D3D11_TEXTURE2D_DESC d{};
        d.Width = info->width;
        d.Height = info->height;
        d.MipLevels = d.ArraySize = 1;
        d.Format = info->format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_TYPELESS : (DXGI_FORMAT)info->format;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        for (int i = 0; i < 3; ++i) {
            ComPtr<ID3D11Texture2D> t;
            if (FAILED(dev->CreateTexture2D(&d, nullptr, &t))) return XR_ERROR_RUNTIME_FAILURE;
            c.images.push_back(t);
        }
        c.h = *h = (XrSwapchain)(uintptr_t)nextHandle++;
        chains.push_back(std::move(c));
        ++made;
        return XR_SUCCESS;
    }
    XrResult DestroySwapchain(XrSwapchain h) {
        std::lock_guard lock(m);
        Chain* c = Of(h);
        if (!c) return XR_ERROR_HANDLE_INVALID;
        ctx->ClearState();
        ctx->Flush();
        for (auto& t : c->images) {
            t->AddRef();
            leftRefs = std::max(leftRefs, t->Release() - 1);
        }
        std::erase_if(chains, [&](const Chain& x) { return x.h == h; });
        ++destroyed;
        return XR_SUCCESS;
    }
    XrResult Images(XrSwapchain h, uint32_t capacity, uint32_t* count, XrSwapchainImageBaseHeader* to) {
        std::lock_guard lock(m);
        Chain* c = Of(h);
        if (!c) return XR_ERROR_HANDLE_INVALID;
        *count = (uint32_t)c->images.size();
        if (!capacity) return XR_SUCCESS;
        auto* im = reinterpret_cast<XrSwapchainImageD3D11KHR*>(to);
        for (uint32_t i = 0; i < *count; ++i) im[i].texture = c->images[i].Get();
        return XR_SUCCESS;
    }
    XrResult Acquire(XrSwapchain h, uint32_t* index) {
        std::lock_guard lock(m);
        Chain* c = Of(h);
        if (!c) return XR_ERROR_HANDLE_INVALID;
        ++acquires;
        if (c->acquired >= 0) ++chainErrors;
        *index = c->next;
        c->acquired = (int)c->next;
        c->next = (c->next + 1) % (uint32_t)c->images.size();
        c->waited = false;
        return XR_SUCCESS;
    }
    XrResult WaitImage(XrSwapchain h) {
        std::lock_guard lock(m);
        Chain* c = Of(h);
        if (!c) return XR_ERROR_HANDLE_INVALID;
        if (c->acquired < 0 || c->waited) ++chainErrors;
        if (timeouts > 0) {
            --timeouts;
            return XR_TIMEOUT_EXPIRED;
        }
        c->waited = true;
        return XR_SUCCESS;
    }
    XrResult Release(XrSwapchain h) {
        std::lock_guard lock(m);
        Chain* c = Of(h);
        if (!c) return XR_ERROR_HANDLE_INVALID;
        if (c->acquired < 0 || !c->waited) ++chainErrors;
        c->last = c->acquired;
        c->acquired = -1;
        return XR_SUCCESS;
    }

private:
    ID3D11Texture2D* Image(XrSwapchain h) {
        Chain* c = Of(h);
        if (!c) return nullptr;
        if (c->acquired >= 0 || c->last < 0) {
            ++chainErrors;
            return nullptr;
        }
        return c->images[c->last].Get();
    }
    void Read(ID3D11Texture2D* t, std::vector<uint8_t>& to) {
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = d.MiscFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> s;
        dev->CreateTexture2D(&d, nullptr, &s);
        ctx->CopyResource(s.Get(), t);
        D3D11_MAPPED_SUBRESOURCE map{};
        if (FAILED(ctx->Map(s.Get(), 0, D3D11_MAP_READ, 0, &map))) return;
        to.resize((size_t)d.Width * d.Height);
        for (UINT y = 0; y < d.Height; ++y)
            for (UINT x = 0; x < d.Width; ++x)
                to[(size_t)y * d.Width + x] = ((const uint8_t*)map.pData)[(size_t)y * map.RowPitch + 4 * x];
        ctx->Unmap(s.Get(), 0);
    }
};

// The runtime's functions, over one at a time.
inline FakeXr* g_fakeXr = nullptr;
inline XrResult XRAPI_CALL FakeXrCreateSession(XrInstance, const XrSessionCreateInfo* i, XrSession* s) {
    return g_fakeXr->CreateSession(i, s);
}
inline XrResult XRAPI_CALL FakeXrWait(XrSession, const XrFrameWaitInfo*, XrFrameState* s) { return g_fakeXr->Wait(s); }
inline XrResult XRAPI_CALL FakeXrBegin(XrSession, const XrFrameBeginInfo*) { return g_fakeXr->frames.Begin(); }
inline XrResult XRAPI_CALL FakeXrEnd(XrSession, const XrFrameEndInfo* i) { return g_fakeXr->End(i); }
inline XrResult XRAPI_CALL FakeXrCreateSwapchain(XrSession, const XrSwapchainCreateInfo* i, XrSwapchain* h) {
    return g_fakeXr->CreateSwapchain(i, h);
}
inline XrResult XRAPI_CALL FakeXrDestroySwapchain(XrSwapchain h) { return g_fakeXr->DestroySwapchain(h); }
inline XrResult XRAPI_CALL FakeXrImages(XrSwapchain h, uint32_t n, uint32_t* c, XrSwapchainImageBaseHeader* i) {
    return g_fakeXr->Images(h, n, c, i);
}
inline XrResult XRAPI_CALL FakeXrAcquire(XrSwapchain h, const XrSwapchainImageAcquireInfo*, uint32_t* i) {
    return g_fakeXr->Acquire(h, i);
}
inline XrResult XRAPI_CALL FakeXrWaitImage(XrSwapchain h, const XrSwapchainImageWaitInfo*) { return g_fakeXr->WaitImage(h); }
inline XrResult XRAPI_CALL FakeXrRelease(XrSwapchain h, const XrSwapchainImageReleaseInfo*) { return g_fakeXr->Release(h); }
// The head moves right at an even pace.
constexpr float kFakeHeadMps = 0.025f;
inline XrResult XRAPI_CALL FakeXrLocateViews(XrSession, const XrViewLocateInfo* i, XrViewState* st, uint32_t, uint32_t* n,
                                             XrView* v) {
    *n = 2;
    st->viewStateFlags = XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
    for (int e = 0; e < 2; ++e) v[e].pose = {{0, 0, 0, 1}, {kFakeHeadMps * (float)((double)(i->displayTime % 1'000'000'000) / 1e9), 0, 0}};
    return XR_SUCCESS;
}
inline XrResult XRAPI_CALL FakeXrDestroySpace(XrSpace h) {
    std::lock_guard lock(g_fakeXr->m);
    g_fakeXr->goneSpaces.push_back(h);
    return XR_SUCCESS;
}
