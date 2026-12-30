#include "windscreen.h"

#include <windows.h>

#include <d3d11_1.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "clones.h"
#include "common.h"
#include "dlaa.h"
#include "sun_fx.h"
#include "windscreen_copy_ps.h"    // kWindscreenCopyPS (fxc from shaders/windscreen.hlsl)
#include "windscreen_dilate_cs.h"  // kWindscreenDilateCS (fxc from shaders/windscreen.hlsl)

namespace qvfr::windscreen {

bool g_curSharp = false;              // the bound pixel shader is the sharpen
bool g_afterSharpen = false;          // the group's sharpen drew

namespace {

constexpr int kMaxLayerPs = 1024;
constexpr int kScratch = 4;  // outer and focus sizes, with room

std::atomic<ID3D11PixelShader*> g_sharpPs[4] = {};
std::atomic<ID3D11PixelShader*> g_layerPs[kMaxLayerPs] = {};
uint32_t g_layerSum[kMaxLayerPs][4] = {};  // DXBC checksum of each (the names in x64\qvfr\ps_dump)
// The vehicle glass among them (rainControlMap_tex: the glass, sun strip and frit). Only these test the glass's depth:
// the other shaders with the shared constants are any transparent object after TAA (other cars' windows, trackside
// glass), which would draw over the outline of whatever stands in front of them.
bool g_layerGlass[kMaxLayerPs] = {};
std::atomic<int> g_layerCount{0}, g_glassCount{0};
std::atomic<bool> g_dead{false};
std::atomic<bool> g_layersOn{true};
std::atomic<int> g_depthSwitch{-1};  // the quad switch "windscreen_depth" over the setting; -1 = the setting

// Render thread, immediate context.

bool g_curLayer = false;              // the bound pixel shader is a layer shader (looked up after the sharpen only)
bool g_curGlass = false;              // ... and a vehicle glass shader
ID3D11PixelShader* g_curPs = nullptr;  // the bound pixel shader (compared only)

ID3D11Resource* g_sharpTarget = nullptr;  // its render target (compared only, no reference)

std::atomic<uint64_t> g_layerSkipped{0}, g_depthBuilds{0},
    g_depthFails{0}, g_depthDraws{0}, g_depthOther{0}, g_earlyUsed{0}, g_earlyMissed{0};
bool g_scaleLogged[2] = {};  // the first glass's depth of each view kind with DLSS SR
int g_logs = 0;

// The glass's depth (shaders/windscreen.hlsl CSDilate): a copy of the scene's depth (D32, no stencil), its depth the
// farthest within the radius; made once per group at the first glass draw. A compute pass, so none of the game's draw
// state changes: the copy in `src`, the result in `mid` (unordered access), copied into `dst` (the depth buffer). One slice
// each: of a slice array (clones.h) the glass reads one eye's.
struct DepthScratch {
    D3D11_TEXTURE2D_DESC desc{};                // the game's texture
    DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;  // of the game's view
    ID3D11Texture2D *src = nullptr, *mid = nullptr, *dst = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
};
DepthScratch g_dep[kScratch];
// Hold the source until the first glass draw so a recycled resource address cannot match.
ID3D11Texture2D* g_earlyDepth = nullptr;
DepthScratch* g_earlyScratch = nullptr;
UINT g_earlySlice = 0;
bool g_earlyMade = false;  // this group: the depth copied at sharpen (DLSS SR), also with radius 0
int g_depNext = 0;
ID3D11ComputeShader* g_dilCs = nullptr;
ID3D11Buffer* g_dcb = nullptr;
bool g_depFailed = false;
ID3D11DepthStencilView* g_dilDsv = nullptr;  // this group's (owned by a scratch)
ID3D11DepthStencilView* g_dilFor = nullptr;  // the game's view it was made from (compared only)
bool g_dilTried = false;                     // this group: made or failed once

// The game's sharpen draw without sharpening (the mod sharpens the finished focus instead).
bool g_focusGroup = false;
ID3D11Device* g_copyDev = nullptr;  // the device of the shader below (compared only)
ID3D11PixelShader* g_copyPs = nullptr;
std::atomic<uint64_t> g_sharpenSkips{0};


template <class T>
void Rel(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

void Fail(const char* where, unsigned long code) {
    if (g_dead.exchange(true)) return;
    Log("Windscreen: ERROR: exception 0x%08lX in %s; off for this session (the game's passes after TAA as they are)",
        code, where);
}

template <class F>
void Protect(const char* where, F&& f) {
    unsigned long code = 0;
    __try {
        f();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Fail(where, code);
    }
}

bool IsSharp(ID3D11PixelShader* ps) {
    if (!ps) return false;
    for (auto& s : g_sharpPs)
        if (s.load(std::memory_order_relaxed) == ps) return true;
    return false;
}

// The layer shader's slot, or -1.
int LayerIndex(ID3D11PixelShader* ps) {
    if (!ps) return -1;
    for (int i = 0; i < kMaxLayerPs; ++i)
        if (g_layerPs[i].load(std::memory_order_relaxed) == ps) return i;
    return -1;
}

bool Contains(const void* code, size_t len, const char* text) {
    const uint8_t* b = (const uint8_t*)code;
    const size_t n = strlen(text);
    return std::search(b, b + len, text, text + n) != b + len;
}


int DepthRadius() {
    const int s = g_depthSwitch.load(std::memory_order_relaxed);
    return std::clamp(s >= 0 ? s : Cfg().windscreenDepth, 0, 3);
}

// The radius in the depth texture's pixels: the setting counts render pixels. With DLSS SR the scene's depth reaches
// the passes after TAA upscaled from the render size by nearest (a render pixel is a block of view pixels), while
// DLSS put the outline anywhere within the block.
int OutputRadius(int radius) {
    clones::SrGroup g;
    if (!clones::SrGroupNow(g) || !g.post || g.rw == 0 || g.ow <= g.rw) return radius;
    const float scale = (float)g.ow / (float)g.rw;
    const int r = std::clamp((int)std::lround(radius * scale), radius, 8);
    const int k = g.kind == clones::Outer ? 0 : 1;
    if (!g_scaleLogged[k]) {
        g_scaleLogged[k] = true;
        Log("Windscreen: glass's depth in %s with DLSS SR: render %ux%u, view %ux%u, radius %d render px = %d px",
            k == 0 ? "outer" : "focus", g.rw, g.rh, g.ow, g.oh, radius, r);
    }
    return r;
}

void ReleaseDepth(DepthScratch& s) {
    Rel(s.srv);
    Rel(s.uav);
    Rel(s.dsv);
    Rel(s.src);
    Rel(s.mid);
    Rel(s.dst);
    s = DepthScratch{};
}

bool EnsureDepthShader(ID3D11Device* dev) {
    if (g_dilCs && g_dcb) return true;
    if (g_depFailed) return false;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 32;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(dev->CreateComputeShader(kWindscreenDilateCS, sizeof(kWindscreenDilateCS), nullptr, &g_dilCs)) ||
        FAILED(dev->CreateBuffer(&bd, nullptr, &g_dcb))) {
        Rel(g_dilCs);
        Rel(g_dcb);
        g_depFailed = true;
        Log("Windscreen: the glass's depth shader could not be made; the glass tests the scene's depth as it is");
        return false;
    }
    return true;
}

void NoteDepth(const char* what, const D3D11_TEXTURE2D_DESC& d) {
    if (g_logs >= 12) return;
    ++g_logs;
    Log("Windscreen: glass's depth not made: %s (depth %ux%u x%u format %d, %u samples)", what, d.Width, d.Height,
        d.ArraySize, (int)d.Format, d.SampleDesc.Count);
}

// A null viewport only saves the depth at sharpen. Dilate at glass using its actual viewport.
ID3D11DepthStencilView* MakeGlassDepth(ID3D11DeviceContext* c, ID3D11DepthStencilView* gameDsv, const D3D11_VIEWPORT* vp,
                                       int radius) {
    ID3D11Resource* res = nullptr;
    gameDsv->GetResource(&res);
    ID3D11Texture2D* tex = nullptr;
    if (res) res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex);
    Rel(res);
    D3D11_TEXTURE2D_DESC td{};
    if (tex) tex->GetDesc(&td);
    D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
    gameDsv->GetDesc(&dd);
    const char* why = nullptr;
    UINT slice = 0, mip = 0;
    if (dd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D) {
        mip = dd.Texture2D.MipSlice;
    } else if (dd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY) {
        mip = dd.Texture2DArray.MipSlice;
        slice = dd.Texture2DArray.FirstArraySlice;
        if (dd.Texture2DArray.ArraySize != 1) why = "the view sees several slices";
    } else {
        why = "the view is not of a 2D texture";
    }
    if (!why && !tex) why = "no texture";
    if (!why && td.SampleDesc.Count != 1) why = "multisampled";
    // D32 only: a compute shader cannot write a format with stencil.
    if (!why && td.Format != DXGI_FORMAT_R32_TYPELESS && td.Format != DXGI_FORMAT_D32_FLOAT) why = "format not handled";
    if (!why && mip != 0) why = "not mip 0";
    ID3D11Device* dev = nullptr;
    c->GetDevice(&dev);
    if (!why && (!dev || !EnsureDepthShader(dev))) why = "no shader";
    DepthScratch* s = nullptr;
    if (!why) {
        for (DepthScratch& d : g_dep)
            if (d.dsv && d.desc.Width == td.Width && d.desc.Height == td.Height && d.desc.Format == td.Format && d.dsvFormat == dd.Format) {
                s = &d;
                break;
            }
        if (!s) {
            s = &g_dep[g_depNext];
            g_depNext = (g_depNext + 1) % kScratch;
            ReleaseDepth(*s);
            D3D11_TEXTURE2D_DESC d = td;
            d.MipLevels = d.ArraySize = 1;
            d.Format = DXGI_FORMAT_R32_TYPELESS;
            d.Usage = D3D11_USAGE_DEFAULT;
            d.CPUAccessFlags = 0;
            d.MiscFlags = 0;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_TEXTURE2D_DESC m = d;
            m.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            D3D11_TEXTURE2D_DESC w = d;
            w.BindFlags = D3D11_BIND_DEPTH_STENCIL;
            D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = DXGI_FORMAT_R32_FLOAT;
            sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            sv.Texture2DArray.MipLevels = 1;
            sv.Texture2DArray.ArraySize = 1;
            D3D11_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.Format = DXGI_FORMAT_R32_FLOAT;
            uv.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
            uv.Texture2DArray.ArraySize = 1;
            const CD3D11_DEPTH_STENCIL_VIEW_DESC wv(D3D11_DSV_DIMENSION_TEXTURE2D, dd.Format);
            const bool ok = SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &s->src)) &&
                            SUCCEEDED(dev->CreateTexture2D(&m, nullptr, &s->mid)) &&
                            SUCCEEDED(dev->CreateTexture2D(&w, nullptr, &s->dst)) &&
                            SUCCEEDED(dev->CreateShaderResourceView(s->src, &sv, &s->srv)) &&
                            SUCCEEDED(dev->CreateUnorderedAccessView(s->mid, &uv, &s->uav)) &&
                            SUCCEEDED(dev->CreateDepthStencilView(s->dst, &wv, &s->dsv));
            if (!ok) {
                ReleaseDepth(*s);
                s = nullptr;
                why = "textures not made";
            } else {
                s->desc = td;
                s->dsvFormat = dd.Format;
                Log("Windscreen: glass's depth textures %ux%u format %d (view format %d; first from slice %u of %u)", td.Width,
                    td.Height, (int)td.Format, (int)dd.Format, slice, td.ArraySize);
            }
        }
    }
    ID3D11DepthStencilView* out = nullptr;
    clones::RawScope raw;  // the views and textures read back from the context are the ones in use
    // The slice by its number: a copy of the whole array would be one of slice 0 alone.
    const UINT sub = D3D11CalcSubresource(0, slice, td.MipLevels);
    if (!why && !vp) {
        c->CopySubresourceRegion(s->src, 0, 0, 0, 0, tex, sub, nullptr);
        g_earlyScratch = s;
        g_earlySlice = slice;
        g_earlyDepth = tex;
        g_earlyMade = true;
        tex = nullptr;  // transfer the reference
    } else if (!why) {
        // Only reuse this group's copy for the same texture and view. A different first
        // draw may overwrite the scratch, so consume the snapshot even on a mismatch.
        const bool early = g_earlyDepth && tex == g_earlyDepth && s == g_earlyScratch && slice == g_earlySlice;
        if (!early) c->CopySubresourceRegion(s->src, 0, 0, 0, 0, tex, sub, nullptr);
        if (early) g_earlyUsed.fetch_add(1, std::memory_order_relaxed);
        else if (g_earlyDepth) g_earlyMissed.fetch_add(1, std::memory_order_relaxed);
        Rel(g_earlyDepth);
        g_earlyScratch = nullptr;
        const UINT l = (UINT)std::max(0.0f, vp->TopLeftX), t = (UINT)std::max(0.0f, vp->TopLeftY);
        const UINT r = std::min(td.Width, (UINT)(vp->TopLeftX + vp->Width));
        const UINT b = std::min(td.Height, (UINT)(vp->TopLeftY + vp->Height));
        struct {
            uint32_t origin[2], size[2], tex[2], slice;
            int32_t radius;
        } cb{{l, t}, {r > l ? r - l : 1, b > t ? b - t : 1}, {td.Width, td.Height}, 0, OutputRadius(radius)};
        static_assert(sizeof(cb) == 32, "DepthParams in shaders/windscreen.hlsl");
        // Compute slot 0 only, the game's put back as it was.
        ID3D11ComputeShader* oCs = nullptr;
        ID3D11Buffer* oCb = nullptr;
        ID3D11ShaderResourceView* oSrv = nullptr;
        ID3D11UnorderedAccessView* oUav = nullptr;
        c->CSGetShader(&oCs, nullptr, nullptr);
        c->CSGetConstantBuffers(0, 1, &oCb);
        c->CSGetShaderResources(0, 1, &oSrv);
        c->CSGetUnorderedAccessViews(0, 1, &oUav);
        c->UpdateSubresource(g_dcb, 0, nullptr, &cb, 0, 0);
        c->CSSetShader(g_dilCs, nullptr, 0);
        c->CSSetConstantBuffers(0, 1, &g_dcb);
        c->CSSetShaderResources(0, 1, &s->srv);
        c->CSSetUnorderedAccessViews(0, 1, &s->uav, nullptr);
        c->Dispatch((td.Width + 7) / 8, (td.Height + 7) / 8, 1);
        ID3D11ShaderResourceView* noSrv = nullptr;
        ID3D11UnorderedAccessView* noUav = nullptr;
        c->CSSetShaderResources(0, 1, &noSrv);
        c->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
        c->CSSetShader(oCs, nullptr, 0);
        c->CSSetConstantBuffers(0, 1, &oCb);
        c->CSSetShaderResources(0, 1, &oSrv);
        c->CSSetUnorderedAccessViews(0, 1, &oUav, nullptr);
        Rel(oCs);
        Rel(oCb);
        Rel(oSrv);
        Rel(oUav);
        c->CopyResource(s->dst, s->mid);
        out = s->dsv;
        if (g_depthBuilds.fetch_add(1, std::memory_order_relaxed) == 0)
            Log("Windscreen: first glass's depth made (%ux%u at %u,%u, radius %d px)", cb.size[0], cb.size[1], l, t,
                cb.radius);
    } else if (vp) {  // counted at the glass draw only: at sharpen the glass tries again
        g_depthFails.fetch_add(1, std::memory_order_relaxed);
        NoteDepth(why, td);
    }
    Rel(dev);
    Rel(tex);
    return out;
}

// The layer shaders that drew after the sharpen, once each: their checksums (x64\qvfr\ps_dump\<checksum>.dxbc).
void NoteLayer(ID3D11PixelShader* ps, int index) {
    static ID3D11PixelShader* seen[32] = {};
    for (auto& s : seen) {
        if (s == ps) return;
        if (s) continue;
        s = ps;
        const uint32_t* h = g_layerSum[index];
        Log("Windscreen: layer pixel shader %p drew after the sharpen: %08x-%08x-%08x-%08x%s", (void*)ps, h[0], h[1], h[2],
            h[3], g_layerGlass[index] ? " (glass)" : "");
        return;
    }
}

// The game's sharpen draw with a shader that only copies the image. False: the shader could not be made (not tried again
// on that device).
bool DrawUnsharpened(ID3D11DeviceContext* c, DrawFn draw, void* arg) {
    ID3D11Device* dev = nullptr;
    c->GetDevice(&dev);
    if (dev != g_copyDev) {
        Rel(g_copyPs);
        g_copyDev = dev;
        if (dev && FAILED(dev->CreatePixelShader(kWindscreenCopyPS, sizeof(kWindscreenCopyPS), nullptr, &g_copyPs)))
            Log("Windscreen: ERROR: the shader that keeps the game from sharpening the focus could not be made; both sharpen");
    }
    Rel(dev);
    if (!g_copyPs) return false;
    sunfx::SetPsRaw(c, g_copyPs);  // below the hook: the other modules still see the game's shader
    draw(arg);
    sunfx::SetPsRaw(c, g_curPs);
    if (!g_sharpenSkips.fetch_add(1, std::memory_order_relaxed))
        Log("Windscreen: the game does not sharpen the focus now, the mod does");
    return true;
}

int g_curIndex = -1;  // the bound layer shader's slot

void ResetGroup() {
    Rel(g_earlyDepth);
    g_earlyScratch = nullptr;
    g_earlyMade = false;
    g_afterSharpen = false;
    g_sharpTarget = nullptr;
    g_curLayer = false;
    g_curGlass = false;
    g_curIndex = -1;
    g_dilDsv = nullptr;
    g_dilFor = nullptr;
    g_dilTried = false;
}

}  // namespace

void OnPixelShaderMade(ID3D11PixelShader* ps, const void* code, size_t len) {
    if (!ps || !code || g_dead.load()) return;
    Protect("CreatePixelShader", [&] {
        // A new shader at the address of a released one.
        for (auto& s : g_sharpPs)
            if (s.load() == ps) s = nullptr;
        for (auto& s : g_layerPs)
            if (s.load() == ps) s = nullptr;
        if (Contains(code, len, "sharp_strength")) {
            bool kept = false;
            for (auto& s : g_sharpPs) {
                ID3D11PixelShader* none = nullptr;
                if (s.compare_exchange_strong(none, ps)) {
                    kept = true;
                    break;
                }
            }
            Log("Windscreen: the game made its sharpen pixel shader (%p, %zu bytes)%s", (void*)ps, len,
                kept ? "" : "; a fifth one, not followed");
        }
        if (Contains(code, len, "VehicleWindscreen")) {
            for (int i = 0; i < kMaxLayerPs; ++i) {
                ID3D11PixelShader* none = nullptr;
                if (g_layerPs[i].compare_exchange_strong(none, ps)) {
                    if (len >= 20) memcpy(g_layerSum[i], (const uint8_t*)code + 4, 16);
                    g_layerGlass[i] = Contains(code, len, "rainControlMap_tex");
                    if (g_layerGlass[i]) g_glassCount.fetch_add(1, std::memory_order_relaxed);
                    g_layerCount.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
            }
        }
    });
}

void OnPixelShaderSet(ID3D11PixelShader* ps) {
    if (g_dead.load(std::memory_order_relaxed)) return;
    g_curSharp = IsSharp(ps);
    g_curPs = ps;
    g_curIndex = g_afterSharpen ? LayerIndex(ps) : -1;
    g_curLayer = g_curIndex >= 0;
    g_curGlass = g_curIndex >= 0 && g_layerGlass[g_curIndex];
}

bool OnDraw(ID3D11DeviceContext* c, DrawFn draw, void* arg) {
    if (g_dead.load(std::memory_order_relaxed)) return false;
    if (!g_curSharp && !g_afterSharpen) return false;
    bool handled = false;
    Protect("draw", [&] {
        if (g_curSharp) {
            if (!g_afterSharpen) {
                ID3D11RenderTargetView* rtv = nullptr;
                ID3D11DepthStencilView* depth = nullptr;
                c->OMGetRenderTargets(1, &rtv, &depth);
                ID3D11Resource* res = nullptr;
                if (rtv) rtv->GetResource(&res);
                g_sharpTarget = res;
                g_afterSharpen = res != nullptr;
                // With DLSS SR the upscaled D32 can read entirely zero by the first glass draw: copy it here, while
                // it still holds the scene's depth. Also with radius 0, where the glass then tests this copy as it is.
                if (g_afterSharpen && depth && clones::SrPostNow() && dlaa::GetUpscalerSwitch() == 0)
                    MakeGlassDepth(c, depth, nullptr, 0);
                Rel(depth);
                Rel(res);
                Rel(rtv);
            }
            if (g_focusGroup && Cfg().focusSharpening) handled = DrawUnsharpened(c, draw, arg);
            return;
        }
        if (!g_curLayer) return;
        ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ID3D11DepthStencilView* dsv = nullptr;
        c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, &dsv);
        ID3D11Resource* res = nullptr;
        if (rtv[0]) rtv[0]->GetResource(&res);
        const bool layer = dsv && res && res == g_sharpTarget;
        Rel(res);
        if (layer) NoteLayer(g_curPs, g_curIndex);
        if (layer && !g_layersOn.load(std::memory_order_relaxed)) {
            g_layerSkipped.fetch_add(1, std::memory_order_relaxed);
            handled = true;
        } else if (layer) {
            const int radius = DepthRadius();
            if (radius > 0 && !g_curGlass) g_depthOther.fetch_add(1, std::memory_order_relaxed);
            if (g_curGlass && (radius > 0 || g_earlyMade)) {
                // The glass's depth: the scene's made farther, once per group (and again for another depth view).
                if (!g_dilTried || g_dilFor != dsv) {
                    D3D11_VIEWPORT vp{};
                    UINT nvp = 1;
                    c->RSGetViewports(&nvp, &vp);
                    g_dilDsv = nvp ? MakeGlassDepth(c, dsv, &vp, radius) : nullptr;
                    g_dilFor = dsv;
                    g_dilTried = true;
                }
                if (g_dilDsv) {
                    {
                        clones::RawScope raw;
                        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, g_dilDsv);
                    }
                    draw(arg);
                    {
                        clones::RawScope raw;
                        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, dsv);
                    }
                    handled = true;
                    g_depthDraws.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        for (auto& r : rtv) Rel(r);
        Rel(dsv);
    });
    return handled;
}

void OnFrameStart() {
    if (g_dead.load(std::memory_order_relaxed)) return;
    ResetGroup();
}

void BeginGroup(bool focus) {
    ResetGroup();
    g_focusGroup = focus;
}

void EndGroup() {
    g_focusGroup = false;
    if (g_dead.load(std::memory_order_relaxed)) return;
    ResetGroup();
}

void SetLayers(bool on) { g_layersOn = on; }
bool GetLayers() { return g_layersOn.load(); }
void SetDepth(int radius) { g_depthSwitch = radius; }
int GetDepth() { return DepthRadius(); }
uint64_t SharpenSkips() { return g_sharpenSkips.load(); }

void LogStats() {
    if (g_dead.load()) return;
    Log("Windscreen: glass's depth radius %d render px: made %llu (not made %llu), glass draws on it %llu, other layer "
        "draws on the game's %llu; layer shaders known %d (glass %d); layers %s (skipped %llu); "
        "the game's sharpening left out in focus draws %llu",
        DepthRadius(), (unsigned long long)g_depthBuilds.load(), (unsigned long long)g_depthFails.load(),
        (unsigned long long)g_depthDraws.load(), (unsigned long long)g_depthOther.load(), g_layerCount.load(),
        g_glassCount.load(), g_layersOn.load() ? "on" : "OFF (switch)", (unsigned long long)g_layerSkipped.load(),
        (unsigned long long)g_sharpenSkips.load());
    Log("Windscreen: with DLSS SR the glass's depth from the copy at sharpen %llu, from the current depth (another "
        "texture or view) %llu",
        (unsigned long long)g_earlyUsed.load(), (unsigned long long)g_earlyMissed.load());
}

void Shutdown() {
    for (DepthScratch& s : g_dep) ReleaseDepth(s);
    Rel(g_dilCs);
    Rel(g_dcb);
    Rel(g_copyPs);
    g_copyDev = nullptr;
    ResetGroup();
}

}  // namespace qvfr::windscreen
