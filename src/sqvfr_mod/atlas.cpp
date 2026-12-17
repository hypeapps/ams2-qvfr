#include "atlas.h"

#include "common.h"
#include "gpu.h"
#include "image_check.h"
#include "views.h"

namespace sqvfr_mod {

DXGI_FORMAT ViewFormat(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return f;
    }
}

ID3D11Texture2D* Atlas::Build(ID3D11DeviceContext* ctx, const qvfr::quad::Views4& v, float uv[4][4],
                              const char** why) {
    *why = nullptr;
    if (!ctx) {
        *why = "no D3D11 device";
        return nullptr;
    }
    if (gen_ != qvfr::gpu::Generation()) Release();
    gen_ = qvfr::gpu::Generation();
    ID3D11Texture2D* src[4] = {v.eye[0].outer, v.eye[1].outer, v.eye[0].focus, v.eye[1].focus};
    D3D11_TEXTURE2D_DESC d[4] = {};
    for (int i = 0; i < 4; ++i) {
        if (!src[i]) {
            *why = "a view is missing";
            return nullptr;
        }
        src[i]->GetDesc(&d[i]);
        if (d[i].SampleDesc.Count != 1 || ViewFormat(d[i].Format) != ViewFormat(d[0].Format)) {
            *why = "the views differ in format or are multisampled";
            return nullptr;
        }
    }
    const uint32_t outer[2][2] = {{d[0].Width, d[0].Height}, {d[1].Width, d[1].Height}};
    const uint32_t focus[2][2] = {{d[2].Width, d[2].Height}, {d[3].Width, d[3].Height}};
    float window[2][4] = {};
    for (int e = 0; e < 2; ++e) {
        const qvfr::quad::EyeLayout& l = v.eye[e].layout;
        if (!l.gridW || !l.gridH) {
            *why = "no 1:1 grid";
            return nullptr;
        }
        window[e][0] = static_cast<float>(l.x0) / l.gridW;
        window[e][1] = static_cast<float>(l.y0) / l.gridH;
        window[e][2] = static_cast<float>(l.focusW) / l.gridW;
        window[e][3] = static_cast<float>(l.focusH) / l.gridH;
    }
    const AtlasLayout a = LayoutAtlas(outer, focus, v.outerOnly, window);
    if (!a.width || a.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || a.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
        *why = "the atlas would be larger than D3D11 allows";
        return nullptr;
    }
    const DXGI_FORMAT fmt = ViewFormat(d[0].Format);
    if (tex_ && (desc_.Width != a.width || desc_.Height != a.height || desc_.Format != fmt)) Release();
    if (!tex_) {
        D3D11_TEXTURE2D_DESC n{};
        n.Width = a.width;
        n.Height = a.height;
        n.MipLevels = 1;
        n.ArraySize = 1;
        n.Format = fmt;
        n.SampleDesc = {1, 0};
        n.Usage = D3D11_USAGE_DEFAULT;
        n.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ID3D11Device* dev = nullptr;
        ctx->GetDevice(&dev);
        const HRESULT hr = dev ? dev->CreateTexture2D(&n, nullptr, &tex_) : E_FAIL;
        if (dev) dev->Release();
        if (FAILED(hr) || !tex_) {
            tex_ = nullptr;
            *why = "the atlas texture could not be made";
            qvfr::Log("Sim-QVFR atlas: cannot make %u x %u fmt %d (0x%08lX)", a.width, a.height, (int)fmt,
                      (unsigned long)hr);
            return nullptr;
        }
        desc_ = n;
        ID3D11Device* srvDev = nullptr;
        ctx->GetDevice(&srvDev);
        if (!srvDev || FAILED(srvDev->CreateShaderResourceView(tex_, nullptr, &srv_))) {
            srv_ = nullptr;
            qvfr::Log("Sim-QVFR atlas: no shader view of the atlas; no image check");
        }
        if (srvDev) srvDev->Release();
        qvfr::Log("Sim-QVFR atlas: %u x %u fmt %d (%s); outer %ux%u + %ux%u fmt %d, focus %ux%u + %ux%u fmt %d",
                  a.width, a.height, (int)fmt, v.outerOnly ? "outer alone" : "four views", outer[0][0], outer[0][1],
                  outer[1][0], outer[1][1], (int)d[0].Format, focus[0][0], focus[0][1], focus[1][0], focus[1][1],
                  (int)d[2].Format);
    }
    const int copies = v.outerOnly ? 2 : 4;
    for (int i = 0; i < copies; ++i) ctx->CopySubresourceRegion(tex_, 0, a.view[i].x, a.view[i].y, 0, src[i], 0, nullptr);
    for (int i = 0; i < 4; ++i)
        for (int k = 0; k < 4; ++k) uv[i][k] = a.uv[i][k];
    // Outer alone would only be compared with itself.
    if (srv_ && !v.outerOnly) {
        for (int e = 0; e < 2; ++e) {
            const CheckWindow c = ImageCheckWindow(a.uv[e], a.uv[2 + e], window[e]);
            qvfr::imgcheck::Window w;
            for (int k = 0; k < 2; ++k) {
                w.focusOffset[k] = c.focusOffset[k];
                w.focusScale[k] = c.focusScale[k];
                w.outerOffset[k] = c.outerOffset[k];
                w.outerScale[k] = c.outerScale[k];
            }
            qvfr::imgcheck::Frame(ctx, e, srv_, srv_, fmt, w);
        }
    }
    ++frames_;
    return tex_;
}

void Atlas::Release() {
    if (srv_) srv_->Release();
    srv_ = nullptr;
    if (tex_) tex_->Release();
    tex_ = nullptr;
    desc_ = {};
}

uint64_t Atlas::TakeFrames() {
    const uint64_t n = frames_;
    frames_ = 0;
    return n;
}

}  // namespace sqvfr_mod
