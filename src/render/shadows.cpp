#include "shadows.h"
#include <d3d11_1.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "common.h"
#include "constant_reads.h"
namespace qvfr::shadows {
std::atomic<bool> g_active{false};
namespace {
using Microsoft::WRL::ComPtr;
struct ShadowPs {
    char sum[40] = "";
    uint32_t transSlot = 0;
    uint32_t transAt = 0;  // 16-byte register-aligned start of float4 cShadowTransitions
};
std::mutex g_m;
std::unordered_map<ID3D11PixelShader*, std::shared_ptr<ShadowPs>> g_ps;
std::atomic<bool> g_enabled{false};
bool g_inPhase2 = false;
// Restore state for BeforeDraw -> AfterDraw (render thread only)
bool g_restoreCb = false;
UINT g_origCbSlot = 0;
ComPtr<ID3D11Buffer> g_origCb;
UINT g_origCbFirst = 0, g_origCbNum = 0;
// GPU-side CB override for cShadowTransitions (zero CPU readback / zero stall).
// Partial CopySubresourceRegion goes into non-CB g_scratchBuf, then whole-buffer CopyResource into g_mainLightCb.
ComPtr<ID3D11Buffer> g_mainLightCb;
ComPtr<ID3D11Buffer> g_scratchBuf;
UINT g_mainLightCbBytes = 0;
ComPtr<ID3D11Buffer> g_transCb;
ID3D11Device* g_cbDev = nullptr;
bool g_loggedFilter = false;
bool EnsureFilterCbs(ID3D11Device* dev, UINT cbBytes) {
    const UINT aligned = (cbBytes + 15u) & ~15u;
    if (!g_transCb || g_cbDev != dev) {
        g_transCb.Reset();
        g_mainLightCb.Reset();
        g_scratchBuf.Reset();
        g_mainLightCbBytes = 0;
        g_cbDev = dev;
        // Smooth 3x3 PCF radii across all 4 cascades (vanilla was 2.447, 0.072, 0.0053, 0.000885).
        const float radii[4] = {1.00f, 0.90f, 0.80f, 0.70f};
        D3D11_BUFFER_DESC td{};
        td.ByteWidth = 16;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{radii, 0, 0};
        if (FAILED(dev->CreateBuffer(&td, &init, &g_transCb))) return false;
    }
    if (!g_mainLightCb || !g_scratchBuf || g_mainLightCbBytes < aligned) {
        g_mainLightCb.Reset();
        g_scratchBuf.Reset();
        const UINT sz = std::max(aligned, 512u);
        D3D11_BUFFER_DESC md{};
        md.ByteWidth = sz;
        md.Usage = D3D11_USAGE_DEFAULT;
        md.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(dev->CreateBuffer(&md, nullptr, &g_mainLightCb))) return false;
        md.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateBuffer(&md, nullptr, &g_scratchBuf))) return false;
        g_mainLightCbBytes = sz;
    }
    return true;
}
void UpdateActive() {
    const bool on = Cfg().shadowFilter;
    g_enabled.store(on, std::memory_order_relaxed);
    g_active.store(on && g_inPhase2, std::memory_order_relaxed);
}
}  // namespace
void OnPixelShaderMade(ID3D11PixelShader* ps, const void* code, size_t len) {
    if (!ps || !code || len < 32) return;
    {
        std::lock_guard lock(g_m);
        g_ps.erase(ps);
    }
    const auto* p = static_cast<const char*>(code);
    bool maybeShadow = false;
    for (size_t i = 0; i + 6 <= len; ++i) {
        if ((p[i] == 'S' || p[i] == 's') && p[i + 1] == 'h' && p[i + 2] == 'a' &&
            p[i + 3] == 'd' && p[i + 4] == 'o' && p[i + 5] == 'w') {
            maybeShadow = true;
            break;
        }
    }
    if (!maybeShadow) return;
    std::vector<dxbc::ConstantRead> reads;
    if (!dxbc::ReadConstants(code, len, reads)) return;
    // Locate cShadowTransitions as a single 16-byte register (ReadConstants reports per-component offsets, so a
    // variant that skips .x would otherwise start at +4/+8/+12 and spill into the next constant register).
    bool hasTrans = false;
    uint32_t transSlot = 0, transReg = 0;
    for (const dxbc::ConstantRead& r : reads) {
        if (r.name != "cShadowTransitions") continue;
        const uint32_t reg = r.at & ~15u;
        if (r.at + r.bytes > reg + 16u) return;
        if (!hasTrans) {
            hasTrans = true;
            transSlot = r.slot;
            transReg = reg;
        } else if (r.slot != transSlot || reg != transReg) {
            return;
        }
    }
    if (!hasTrans) return;
    for (const dxbc::ConstantRead& r : reads) {
        if (r.slot == transSlot && r.name != "cShadowTransitions" &&
            r.at < transReg + 16u && r.at + r.bytes > transReg)
            return;
    }
    uint32_t s[4];
    memcpy(s, static_cast<const uint8_t*>(code) + 4, sizeof(s));
    auto sp = std::make_shared<ShadowPs>();
    snprintf(sp->sum, sizeof(sp->sum), "%08x-%08x-%08x-%08x", s[0], s[1], s[2], s[3]);
    sp->transSlot = transSlot;
    sp->transAt = transReg;
    std::lock_guard lock(g_m);
    g_ps[ps] = std::move(sp);
}
void OnFrameStart() { UpdateActive(); }
bool Enabled() { return g_enabled.load(std::memory_order_relaxed); }
void BeginPhase2() {
    g_inPhase2 = true;
    UpdateActive();
}
void EndPhase2() {
    if (!g_inPhase2) return;
    g_inPhase2 = false;
    UpdateActive();
}
void BeforeDraw(ID3D11DeviceContext* c) {
    g_restoreCb = false;
    if (!g_inPhase2 || !Cfg().shadowFilter) return;
    ComPtr<ID3D11PixelShader> ps;
    c->PSGetShader(&ps, nullptr, nullptr);
    if (!ps) return;
    std::shared_ptr<ShadowPs> sp;
    {
        std::lock_guard lock(g_m);
        auto it = g_ps.find(ps.Get());
        if (it != g_ps.end()) sp = it->second;
    }
    if (!sp) return;
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    ComPtr<ID3D11DeviceContext1> c1;
    c->QueryInterface(IID_PPV_ARGS(&c1));
    g_origCb.Reset();
    g_origCbSlot = sp->transSlot;
    g_origCbFirst = g_origCbNum = 0;
    if (c1)
        c1->PSGetConstantBuffers1(sp->transSlot, 1, &g_origCb, &g_origCbFirst, &g_origCbNum);
    else
        c->PSGetConstantBuffers(sp->transSlot, 1, &g_origCb);
    if (!g_origCb || !dev) return;
    D3D11_BUFFER_DESC bd{};
    g_origCb->GetDesc(&bd);
    const UINT baseByte = g_origCbFirst * 16;
    const UINT winBytes = g_origCbNum
                              ? std::min(g_origCbNum * 16, bd.ByteWidth - std::min(baseByte, bd.ByteWidth))
                              : bd.ByteWidth;
    if (sp->transAt + 16 > winBytes || !EnsureFilterCbs(dev.Get(), winBytes)) return;
    const D3D11_BOX srcBox{baseByte, 0, 0, baseByte + winBytes, 1, 1};
    c->CopySubresourceRegion(g_scratchBuf.Get(), 0, 0, 0, 0, g_origCb.Get(), 0, &srcBox);
    c->CopySubresourceRegion(g_scratchBuf.Get(), 0, sp->transAt, 0, 0, g_transCb.Get(), 0, nullptr);
    c->CopyResource(g_mainLightCb.Get(), g_scratchBuf.Get());
    ID3D11Buffer* b = g_mainLightCb.Get();
    c->PSSetConstantBuffers(sp->transSlot, 1, &b);
    g_restoreCb = true;
    if (!g_loggedFilter) {
        g_loggedFilter = true;
        Log("Shadows: shadow_filter active on PS %s (cb%u +%u -> 1.00, 0.90, 0.80, 0.70)",
            sp->sum, sp->transSlot, sp->transAt);
    }
}
void AfterDraw(ID3D11DeviceContext* c) {
    if (!g_restoreCb) return;
    g_restoreCb = false;
    ComPtr<ID3D11DeviceContext1> c1;
    c->QueryInterface(IID_PPV_ARGS(&c1));
    ID3D11Buffer* b = g_origCb.Get();
    if (c1 && g_origCbNum)
        c1->PSSetConstantBuffers1(g_origCbSlot, 1, &b, &g_origCbFirst, &g_origCbNum);
    else
        c->PSSetConstantBuffers(g_origCbSlot, 1, &b);
    g_origCb.Reset();
}
void Shutdown() {
    g_enabled.store(false, std::memory_order_relaxed);
    g_active.store(false, std::memory_order_relaxed);
    g_mainLightCb.Reset();
    g_scratchBuf.Reset();
    g_transCb.Reset();
    g_cbDev = nullptr;
    g_origCb.Reset();
    std::lock_guard lock(g_m);
    g_ps.clear();
}
}  // namespace qvfr::shadows
