#include "fixation_depth.h"

#include <algorithm>
#include <mutex>

#include "fixation_depth_cs.h"  // kFixationDepthCS (fxc from shaders/fixation_depth.hlsl)

namespace qvfr::fixdepth {
namespace {

template <class T>
void Rel(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

struct Params {
    int32_t center[2], min[2], max[2];
    int32_t halfStep;
    uint32_t slice;
    float farM, nearM;
    float pad[2];
};
static_assert(sizeof(Params) == 48, "FixParams in shaders/fixation_depth.hlsl");

// Views of the game's linear depth, by texture (the game's, outer's clone or MVR's copy): referenced, so a pointer is
// never another texture's.
struct SrvEntry {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
};
constexpr int kSrvs = 4;

std::mutex g_m;
ID3D11Device* g_dev = nullptr;  // the objects' device (compared only)
ID3D11ComputeShader* g_cs = nullptr;
ID3D11Buffer* g_cb = nullptr;
ID3D11Texture2D* g_out = nullptr;
ID3D11UnorderedAccessView* g_uav = nullptr;
SrvEntry g_srv[kSrvs];
int g_srvNext = 0;
bool g_failed = false;  // the shader or the output could not be made on this device

void ReleaseLocked() {
    Rel(g_cs);
    Rel(g_cb);
    Rel(g_out);
    Rel(g_uav);
    for (SrvEntry& e : g_srv) {
        Rel(e.srv);
        Rel(e.tex);
    }
    g_srvNext = 0;
    g_dev = nullptr;
    g_failed = false;
}

bool EnsureLocked(ID3D11Device* dev) {
    if (dev != g_dev) {
        ReleaseLocked();
        g_dev = dev;
    }
    if (g_cs) return true;
    if (g_failed) return false;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(Params);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = kSize;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32_TYPELESS;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_FLOAT;
    ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    const bool ok = SUCCEEDED(dev->CreateComputeShader(kFixationDepthCS, sizeof(kFixationDepthCS), nullptr, &g_cs)) &&
                    SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &g_cb)) &&
                    SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &g_out)) &&
                    SUCCEEDED(dev->CreateUnorderedAccessView(g_out, &ud, &g_uav));
    if (!ok) {
        ReleaseLocked();
        g_dev = dev;
        g_failed = true;
    }
    return ok;
}

ID3D11ShaderResourceView* SrvLocked(ID3D11Device* dev, ID3D11Texture2D* tex, const D3D11_TEXTURE2D_DESC& d) {
    for (const SrvEntry& e : g_srv)
        if (e.tex == tex) return e.srv;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    sd.Texture2DArray.MipLevels = 1;
    sd.Texture2DArray.ArraySize = d.ArraySize;
    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(dev->CreateShaderResourceView(tex, &sd, &srv))) return nullptr;
    SrvEntry& e = g_srv[g_srvNext];
    g_srvNext = (g_srvNext + 1) % kSrvs;
    Rel(e.srv);
    Rel(e.tex);
    e.tex = tex;
    e.tex->AddRef();
    e.srv = srv;
    return srv;
}

}  // namespace

ID3D11Texture2D* Make(ID3D11DeviceContext* c, const Request& r, const char** why) {
    const char* no = nullptr;
    D3D11_TEXTURE2D_DESC d{};
    if (!c || !r.linear) no = "no depth texture";
    if (!no) {
        r.linear->GetDesc(&d);
        if (d.Format != DXGI_FORMAT_R32_FLOAT && d.Format != DXGI_FORMAT_R32_TYPELESS) no = "the depth is not R32";
        else if (d.SampleDesc.Count != 1) no = "the depth is multisampled";
        else if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE)) no = "the depth has no shader view";
        else if (r.slice >= d.ArraySize) no = "no such slice";
        else if (!r.viewW || !r.viewH || r.viewX + r.viewW > d.Width || r.viewY + r.viewH > d.Height)
            no = "the view is not inside the depth texture";
        else if (!(r.farM > 0)) no = "no far plane";
    }
    ID3D11Texture2D* out = nullptr;
    if (!no) {
        std::lock_guard lock(g_m);
        ID3D11Device* dev = nullptr;
        c->GetDevice(&dev);
        ID3D11ShaderResourceView* srv = nullptr;
        if (!dev || !EnsureLocked(dev)) no = "the pass's objects could not be made";
        else if (!(srv = SrvLocked(dev, r.linear, d))) no = "no shader view of the depth";
        if (dev) dev->Release();
        if (!no) {
            const int32_t x1 = (int32_t)(r.viewX + r.viewW) - 1, y1 = (int32_t)(r.viewY + r.viewH) - 1;
            const Params p{{std::clamp(r.px, (int32_t)r.viewX, x1), std::clamp(r.py, (int32_t)r.viewY, y1)},
                           {(int32_t)r.viewX, (int32_t)r.viewY},
                           {x1, y1},
                           std::max(1, r.halfStep),
                           r.slice,
                           r.farM,
                           kNearM,
                           {}};
            ID3D11ComputeShader* oCs = nullptr;
            ID3D11Buffer* oCb = nullptr;
            ID3D11ShaderResourceView* oSrv = nullptr;
            ID3D11UnorderedAccessView* oUav = nullptr;
            c->CSGetShader(&oCs, nullptr, nullptr);
            c->CSGetConstantBuffers(0, 1, &oCb);
            c->CSGetShaderResources(0, 1, &oSrv);
            c->CSGetUnorderedAccessViews(0, 1, &oUav);
            c->UpdateSubresource(g_cb, 0, nullptr, &p, 0, 0);
            c->CSSetShader(g_cs, nullptr, 0);
            c->CSSetConstantBuffers(0, 1, &g_cb);
            c->CSSetShaderResources(0, 1, &srv);
            c->CSSetUnorderedAccessViews(0, 1, &g_uav, nullptr);
            c->Dispatch(1, 1, 1);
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
            out = g_out;
        }
    }
    if (why) *why = no;
    return out;
}

void Release() {
    std::lock_guard lock(g_m);
    ReleaseLocked();
}

}  // namespace qvfr::fixdepth
