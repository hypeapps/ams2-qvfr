// qvfr_mvr_test --four-views: outer and focus of both eyes in one pass, on the first NVIDIA card.
//
// Two ways, both with a vertex shader whose outputs depend on the eye (view space normal, vector to the camera, fog), as
// all scene shaders of the game have them:
//   A  four instances: the shader runs once per view and picks the view's slice and viewport.
//   B  two instances, one per eye: the shader writes the eye's slice to SV_RenderTargetArrayIndex, and Multi-View
//      Rendering adds the focus of that eye (NV_POSITION_VIEW_1, renderTargetIndexOffset).
// One pass has the object matrices of the left eye only, so the shader makes the right eye's: worldView * E * P[1].
//
// RunFourViewsTests compares each way with one draw per view by a plain shader with the same arithmetic: which slice each
// view lands in, every pixel, and the slice the pixel shader reads. RunFourViewsPerf compares them with today's two
// passes (one per eye, each with outer and focus).

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <nvapi.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "test_device.h"

using Microsoft::WRL::ComPtr;

namespace {

void Out(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
}

enum class Way {
    Single,     // one view per draw
    MvrPair,    // one eye per pass, focus with Multi-View Rendering (the proxy on NVIDIA)
    InstPair,   // one eye per pass, focus as a second instance ([mvr] mode=instancing)
    Inst4,      // A
    Hybrid,     // B
};
bool UsesMvr(Way w) { return w == Way::MvrPair || w == Way::Hybrid; }

constexpr UINT kEyeSlot = 12, kObjSlot = 13;  // the game's slots of the camera and the object constants
UINT kOuterW = 1192, kOuterH = 1000, kFocusW = 1111, kFocusH = 931;  // RunFourViewsPerf changes them

const char* kVs = R"(
cbuffer Eye : register(b12) {
  row_major float4x4 P[2]; row_major float4x4 E; float4 cam[2]; float4 focus[2];
  uint4 sel;      // eye and view (0 outer, 1 focus) of a pass that draws only those
  uint4 slices;   // slice of outer L, outer R, focus L, focus R
  float4 corner;  // focus's part of a slice, for one viewport
};
cbuffer Obj : register(b13) { row_major float4x4 worldViewProj; float4 col; row_major float4x4 world; row_major float4x4 worldView; };
struct O {
  precise float4 pos : SV_Position;
  nointerpolation float4 id : COLOR0;
  float4 normal : NORMAL0; float4 toCam : TEXCOORD0; float4 fog : TEXCOORD1; float4 uv : TEXCOORD2;
#if WRITES_SLICE
  uint slice : SV_RenderTargetArrayIndex;
#endif
#if WRITES_VIEWPORT
  uint viewport : SV_ViewportArrayIndex;
#endif
#if CORNER
  float4 clip0 : SV_ClipDistance0;
#endif
#if MVR
  precise float4 pos1 : NV_POSITION_VIEW_1_SEMANTIC;
  float4 clip1 : NV_CLIP_DISTANCE_0_VIEW_1_SEMANTIC;
#endif
};
// precise: every way computes a position in the same steps, so the images can be equal bit by bit.
float4 Focus(float4 p, uint eye) {
  precise float4 r = float4(focus[eye].x * p.x + focus[eye].y * p.w, focus[eye].z * p.y + focus[eye].w * p.w, p.z, p.w);
  return r;
}
float4 ToCorner(float4 p) {
  precise float4 r = float4(corner.x * p.x + (corner.x - 1) * p.w, corner.y * p.y + (1 - corner.y) * p.w, p.z, p.w);
  return r;
}
float4 CornerClip(float4 p) { return float4((2 * corner.x - 1) * p.w - p.x, p.y - (1 - 2 * corner.y) * p.w, p.w, p.w); }
O main(float4 p : POSITION, float4 n : NORMAL
#if INSTANCED
  , uint inst : SV_InstanceID
#endif
) {
  O o;
#if WAY == 3
  uint eye = inst & 1, view = (inst >> 1) & 1;
#elif WAY == 4
  uint eye = inst & 1, view = 0;
#elif WAY == 2
  uint eye = sel.x, view = inst & 1;
#else
  uint eye = sel.x, view = sel.y;
#endif
#if EYE_FROM_LEFT
  float4x4 wv = worldView;
  if (eye) wv = mul(worldView, E);
  precise float4 clip = mul(mul(p, wv), P[eye]);
#else
  float4x4 wv = worldView;
  precise float4 clip = mul(p, worldViewProj);
#endif
  float4 w = mul(p, world);
  o.id = float4(col.x, eye * 0.25 + 0.25, 0, 0);
  o.normal = float4(mul(n.xyz, (float3x3)wv), mul(p, wv).z);
  o.toCam = float4(cam[eye].xyz - w.xyz, 1);
  o.fog = float4(1 - exp(-dot(o.toCam.xyz, o.toCam.xyz) * 0.01), normalize(o.toCam.xyz));
  o.uv = float4(p.xy, n.xy);
#if MVR
  o.pos = clip; o.clip0 = float4(1, 1, 1, 1);
  o.pos1 = ToCorner(Focus(clip, eye)); o.clip1 = CornerClip(o.pos1);
#else
  o.pos = view ? Focus(clip, eye) : clip;
#if CORNER
  if (view) o.pos = ToCorner(o.pos);
  o.clip0 = view ? CornerClip(o.pos) : float4(1, 1, 1, 1);
#endif
#endif
#if WRITES_SLICE
  o.slice = slices[view * 2 + eye];
#endif
#if WRITES_VIEWPORT
  o.viewport = view;
#endif
  return o;
}
)";

// Red: the triangle's object; green: eye-dependent outputs of the vertex shader; blue: the eye the vertex shader ran for;
// alpha: the slice the pixel shader reads (a constant in the reference).
const char* kPs = R"(
cbuffer Ref : register(b0) { uint4 refSlice; };
struct I {
  float4 pos : SV_Position;
  nointerpolation float4 id : COLOR0;
  float4 normal : NORMAL0; float4 toCam : TEXCOORD0; float4 fog : TEXCOORD1; float4 uv : TEXCOORD2;
#if READS_SLICE
  uint slice : SV_RenderTargetArrayIndex;
#endif
};
float4 main(I i) : SV_Target {
#if READS_SLICE
  uint s = i.slice;
#else
  uint s = refSlice.x;
#endif
  float v = frac(i.normal.x * 3.1 + i.normal.w + dot(i.toCam.xyz, float3(0.31, 0.17, 0.05)) + i.fog.x + i.uv.x);
  return float4(i.id.x, v, i.id.y, (s * 50 + 25) / 255.0);
}
)";

struct Matrix {
    float m[4][4];
};
Matrix Mul(const Matrix& a, const Matrix& b) {
    Matrix r = {};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) r.m[i][j] += a.m[i][k] * b.m[k][j];
    return r;
}

struct EyeCb {
    Matrix p[2];
    Matrix e;
    float cam[2][4];
    float focus[2][4];
    uint32_t sel[4];
    uint32_t slices[4];
    float corner[4];
};
struct ObjCb {  // the size and the first fields of the game's COMMON_BUFFER1
    Matrix worldViewProj;
    float col[4];
    Matrix world, worldView;
    float rest[64];
};
static_assert(sizeof(ObjCb) == 464);

struct Random {
    uint32_t seed = 12345;
    float operator()() { return static_cast<float>((seed = seed * 1664525u + 1013904223u) >> 8) / 16777216.0f; }
};

struct Target {
    ComPtr<ID3D11Texture2D> color, depth;
    std::vector<ComPtr<ID3D11RenderTargetView>> rtv;  // per slice, then all slices
    std::vector<ComPtr<ID3D11DepthStencilView>> dsv;
    UINT samples = 1;
};
constexpr UINT kSlices = 4;

struct Shaders {
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
};

ComPtr<ID3DBlob> Build(const char* src, const char* target, const std::vector<std::pair<const char*, int>>& defines) {
    std::vector<std::string> values;
    for (const auto& d : defines) values.push_back(std::to_string(d.second));
    std::vector<D3D_SHADER_MACRO> macros;
    for (size_t i = 0; i < defines.size(); ++i) macros.push_back({defines[i].first, values[i].c_str()});
    macros.push_back({nullptr, nullptr});
    ComPtr<ID3DBlob> code, err;
    if (FAILED(D3DCompile(src, strlen(src), target, macros.data(), nullptr, "main", target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                          &code, &err)))
        Out("  compile failed: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
    return code;
}

class Scene {
public:
    bool Open(bool debug, bool print) {
        if (!OpenTestDevice(d_, kVendorNvidia, debug, print) || !d_.anyShaderSlice) return false;
        dev_ = d_.dev.Get();
        ctx_ = d_.ctx.Get();
        if (debug) d_.dev.As(&info_);
        NV_QUERY_MULTIVIEW_SUPPORT_PARAMS q = {};
        q.version = NV_QUERY_MULTIVIEW_SUPPORT_PARAMS_VER;
        if (NvAPI_Initialize() != NVAPI_OK || NvAPI_D3D_QueryMultiViewSupport(dev_, &q) != NVAPI_OK || !q.bMultiViewSupported)
            return Out("no Multi-View Rendering\n"), false;
        // The projections and the eye distance of the user's headset; the eyes look the same way.
        const float m20[2] = {0.0892f, -0.0891f};
        for (int e = 0; e < 2; ++e) {
            eye_.p[e] = {{{0.8054f, 0, 0, 0}, {0, 0.9651f, 0, 0}, {m20[e], 0, 1, 1}, {0, 0, -0.04f, 0}}};
            const float f[4] = {2.5f, e ? -0.2f : 0.2f, 2.5f, -0.1f};
            memcpy(eye_.focus[e], f, sizeof(f));
        }
        eye_.e = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {-0.0605f, 0, 0, 1}}};
        eye_.cam[1][0] = 0.0605f;
        eye_.corner[0] = static_cast<float>(kFocusW) / kOuterW;
        eye_.corner[1] = static_cast<float>(kFocusH) / kOuterH;
        for (UINT i = 0; i < 4; ++i) eye_.slices[i] = i;
        const CD3D11_BUFFER_DESC eb(sizeof(EyeCb), D3D11_BIND_CONSTANT_BUFFER);
        const CD3D11_BUFFER_DESC ob(sizeof(ObjCb), D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
        const CD3D11_BUFFER_DESC rb(16, D3D11_BIND_CONSTANT_BUFFER);
        CD3D11_RASTERIZER_DESC rd{CD3D11_DEFAULT()};
        rd.CullMode = D3D11_CULL_NONE;
        const CD3D11_TEXTURE2D_DESC td(DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 1, D3D11_BIND_SHADER_RESOURCE);
        const CD3D11_SAMPLER_DESC sd{CD3D11_DEFAULT()};
        ComPtr<ID3D11Texture2D> tex;
        return SUCCEEDED(dev_->CreateBuffer(&eb, nullptr, &eyeCb_)) && SUCCEEDED(dev_->CreateBuffer(&ob, nullptr, &objCb_)) &&
               SUCCEEDED(dev_->CreateBuffer(&rb, nullptr, &refCb_)) && SUCCEEDED(dev_->CreateRasterizerState(&rd, &raster_)) &&
               SUCCEEDED(dev_->CreateTexture2D(&td, nullptr, &tex)) &&
               SUCCEEDED(dev_->CreateShaderResourceView(tex.Get(), nullptr, &material_)) &&
               SUCCEEDED(dev_->CreateSamplerState(&sd, &sampler_));
    }

    // `corner`: one viewport, focus in the corner of its slice. `eyeFromLeft`: the right eye's matrices made in the shader.
    bool MakeShaders(Way way, bool corner, bool eyeFromLeft, bool readsSlice, Shaders& s) {
        const bool four = way == Way::Inst4 || way == Way::Hybrid;
        const auto vs = Build(kVs, "vs_5_0",
                              {{"WAY", way == Way::Inst4 ? 3 : way == Way::Hybrid ? 4 : way == Way::InstPair ? 2 : 0},
                               {"INSTANCED", four || way == Way::InstPair},
                               {"MVR", UsesMvr(way)},
                               {"CORNER", corner},
                               {"WRITES_SLICE", four || way == Way::InstPair},
                               {"WRITES_VIEWPORT", way == Way::Inst4 || way == Way::InstPair},
                               {"EYE_FROM_LEFT", eyeFromLeft}});
        const auto ps = Build(kPs, "ps_5_0", {{"READS_SLICE", readsSlice}});
        if (!vs || !ps) return false;
        if (UsesMvr(way)) {
            NV_CUSTOM_SEMANTIC sem[2] = {};
            sem[0].version = sem[1].version = NV_CUSTOM_SEMANTIC_VERSION;
            sem[0].NVCustomSemanticType = NV_POSITION_SEMANTIC;
            strcpy_s(sem[0].NVCustomSemanticNameString, "NV_POSITION");
            sem[1].NVCustomSemanticType = NV_CLIP_DISTANCE_0_SEMANTIC;
            strcpy_s(sem[1].NVCustomSemanticNameString, "NV_CLIP_DISTANCE_0");
            NvAPI_D3D11_CREATE_VERTEX_SHADER_EX args = {};
            args.version = NVAPI_D3D11_CREATEVERTEXSHADEREX_VERSION;
            args.NumCustomSemantics = 2;
            args.pCustomSemantics = sem;
            const NvAPI_Status st = NvAPI_D3D11_CreateVertexShaderEx(dev_, vs->GetBufferPointer(), vs->GetBufferSize(), nullptr,
                                                                     &args, &s.vs);
            if (st != NVAPI_OK || !s.vs) return Out("  CreateVertexShaderEx: %d\n", static_cast<int>(st)), false;
        } else if (FAILED(dev_->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &s.vs))) {
            return false;
        }
        if (!layout_) {
            const D3D11_INPUT_ELEMENT_DESC ie[] = {
                {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
                {"NORMAL", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0}};
            if (FAILED(dev_->CreateInputLayout(ie, 2, vs->GetBufferPointer(), vs->GetBufferSize(), &layout_))) return false;
        }
        return SUCCEEDED(dev_->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &s.ps));
    }

    bool MakeTarget(UINT samples, Target& t) {
        t = {};
        t.samples = samples;
        const CD3D11_TEXTURE2D_DESC c(DXGI_FORMAT_R8G8B8A8_UNORM, kOuterW, kOuterH, kSlices, 1, D3D11_BIND_RENDER_TARGET,
                                      D3D11_USAGE_DEFAULT, 0, samples);
        const CD3D11_TEXTURE2D_DESC z(DXGI_FORMAT_D32_FLOAT, kOuterW, kOuterH, kSlices, 1, D3D11_BIND_DEPTH_STENCIL,
                                      D3D11_USAGE_DEFAULT, 0, samples);
        if (FAILED(dev_->CreateTexture2D(&c, nullptr, &t.color)) || FAILED(dev_->CreateTexture2D(&z, nullptr, &t.depth)))
            return false;
        for (UINT i = 0; i <= kSlices; ++i) {
            const UINT first = i < kSlices ? i : 0, count = i < kSlices ? 1 : kSlices;
            const CD3D11_RENDER_TARGET_VIEW_DESC r(
                samples > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D11_RTV_DIMENSION_TEXTURE2DARRAY, c.Format, 0, first,
                count);
            const CD3D11_DEPTH_STENCIL_VIEW_DESC d(
                samples > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D11_DSV_DIMENSION_TEXTURE2DARRAY, z.Format, 0, first,
                count);
            t.rtv.emplace_back();
            t.dsv.emplace_back();
            if (FAILED(dev_->CreateRenderTargetView(t.color.Get(), &r, &t.rtv.back())) ||
                FAILED(dev_->CreateDepthStencilView(t.depth.Get(), &d, &t.dsv.back())))
                return false;
        }
        return true;
    }

    // `draws` objects of `triangles` each, in front of the eyes.
    bool MakeObjects(UINT draws, UINT triangles) {
        Random rnd;
        const uint32_t n = std::max(1u, static_cast<uint32_t>(std::sqrt(triangles / 2.0) + 0.5));
        std::vector<float> v;
        std::vector<uint32_t> idx;
        for (uint32_t y = 0; y <= n; ++y)
            for (uint32_t x = 0; x <= n; ++x) {
                const float a = rnd() - 0.5f, b = rnd() - 0.5f;
                v.insert(v.end(), {0.5f * x / n, 0.5f * y / n, 0.05f * rnd(), 1, a, b, -std::sqrt(1 - a * a - b * b), 0});
            }
        for (uint32_t y = 0; y < n; ++y)
            for (uint32_t x = 0; x < n; ++x) {
                const uint32_t a = y * (n + 1) + x, b = a + n + 1;
                idx.insert(idx.end(), {a, b, a + 1, a + 1, b, b + 1});
            }
        indices_ = static_cast<UINT>(idx.size());
        const CD3D11_BUFFER_DESC vd(static_cast<UINT>(v.size() * 4), D3D11_BIND_VERTEX_BUFFER);
        const CD3D11_BUFFER_DESC id(static_cast<UINT>(idx.size() * 4), D3D11_BIND_INDEX_BUFFER);
        const D3D11_SUBRESOURCE_DATA vs = {v.data(), 0, 0}, is = {idx.data(), 0, 0};
        vb_.Reset();
        ib_.Reset();
        if (FAILED(dev_->CreateBuffer(&vd, &vs, &vb_)) || FAILED(dev_->CreateBuffer(&id, &is, &ib_))) return false;
        for (auto& o : objects_) o.assign(draws, {});
        for (UINT i = 0; i < draws; ++i) {
            const float angle = rnd() * 6.283f, c = std::cos(angle), s = std::sin(angle), z = 2.0f + rnd() * 12.0f;
            ObjCb o = {};
            o.world = {{{c, s, 0, 0}, {-s, c, 0, 0}, {0, 0, 1, 0}, {(rnd() - 0.5f) * 2.4f * z, (rnd() - 0.5f) * 2.0f * z, z, 1}}};
            o.col[0] = static_cast<float>(1 + i % 255) / 255.0f;
            for (int e = 0; e < 2; ++e) {
                o.worldView = e ? Mul(o.world, eye_.e) : o.world;  // the left eye is at the origin
                o.worldViewProj = Mul(o.worldView, eye_.p[e]);
                objects_[e][i] = o;
            }
        }
        return true;
    }

    void SetSlices(const UINT (&s)[4]) {
        for (int i = 0; i < 4; ++i) eye_.slices[i] = s[i];
    }

    // One pass: the views `way` draws in one go, or eye and view `eye`, `view`. `focusPercent` (A and InstPair): the rest of
    // the draws gets no focus instances.
    void Pass(Way way, const Shaders& s, Target& t, UINT slice, int eye, int view, bool corner, bool eyeFromLeft,
              UINT focusPercent = 100, const UINT* offsets = nullptr) {
        ID3D11DeviceContext* c = ctx_;
        eye_.sel[0] = static_cast<uint32_t>(eye);
        eye_.sel[1] = static_cast<uint32_t>(view);
        c->UpdateSubresource(eyeCb_.Get(), 0, nullptr, &eye_, 0, 0);
        const UINT stride = 32, offset = 0;
        c->IASetInputLayout(layout_.Get());
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(s.vs.Get(), nullptr, 0);
        c->PSSetShader(s.ps.Get(), nullptr, 0);
        c->RSSetState(raster_.Get());
        const CD3D11_VIEWPORT outer(0.0f, 0.0f, float(kOuterW), float(kOuterH)), focus(0.0f, 0.0f, float(kFocusW), float(kFocusH));
        const D3D11_VIEWPORT vps[2] = {view && !corner ? focus : outer, focus};
        c->RSSetViewports(way == Way::Inst4 || way == Way::InstPair ? 2 : 1, vps);
        c->OMSetRenderTargets(1, t.rtv[slice].GetAddressOf(), t.dsv[slice].Get());
        if (UsesMvr(way)) MultiView(2, offsets);
        const auto& objects = objects_[eyeFromLeft ? 0 : eye];
        for (UINT i = 0; i < objects.size(); ++i) {
            const bool inFocus = i * 37 % 100 < focusPercent;
            if (way == Way::Single && view && !inFocus) continue;
            D3D11_MAPPED_SUBRESOURCE map;
            if (SUCCEEDED(c->Map(objCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
                memcpy(map.pData, &objects[i], sizeof(ObjCb));
                c->Unmap(objCb_.Get(), 0);
            }
            c->IASetVertexBuffers(0, 1, vb_.GetAddressOf(), &stride, &offset);
            c->IASetIndexBuffer(ib_.Get(), DXGI_FORMAT_R32_UINT, 0);
            c->VSSetConstantBuffers(kEyeSlot, 1, eyeCb_.GetAddressOf());
            c->VSSetConstantBuffers(kObjSlot, 1, objCb_.GetAddressOf());
            c->PSSetConstantBuffers(0, 1, refCb_.GetAddressOf());
            c->PSSetShaderResources(0, 1, material_.GetAddressOf());
            c->PSSetSamplers(0, 1, sampler_.GetAddressOf());
            switch (way) {
                case Way::Inst4: c->DrawIndexedInstanced(indices_, inFocus ? 4 : 2, 0, 0, 0); break;
                case Way::InstPair: c->DrawIndexedInstanced(indices_, inFocus ? 2 : 1, 0, 0, 0); break;
                case Way::Hybrid: c->DrawIndexedInstanced(indices_, 2, 0, 0, 0); break;
                default: c->DrawIndexed(indices_, 0, 0); break;
            }
        }
        if (UsesMvr(way)) MultiView(1, nullptr);
    }

    void Clear(Target& t) {
        const float zero[4] = {};
        ctx_->ClearRenderTargetView(t.rtv[kSlices].Get(), zero);
        ctx_->ClearDepthStencilView(t.dsv[kSlices].Get(), D3D11_CLEAR_DEPTH, 1, 0);
    }
    void SetReferenceSlice(uint32_t s) {
        const uint32_t v[4] = {s};
        ctx_->UpdateSubresource(refCb_.Get(), 0, nullptr, v, 0, 0);
    }

    std::vector<uint32_t> Read(Target& t, UINT slice) {
        const DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM;
        const CD3D11_TEXTURE2D_DESC one(f, kOuterW, kOuterH, 1, 1, D3D11_BIND_RENDER_TARGET);
        const CD3D11_TEXTURE2D_DESC st(f, kOuterW, kOuterH, 1, 1, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
        ComPtr<ID3D11Texture2D> single, staging;
        dev_->CreateTexture2D(&one, nullptr, &single);
        dev_->CreateTexture2D(&st, nullptr, &staging);
        const UINT sub = D3D11CalcSubresource(0, slice, 1);
        if (t.samples > 1)
            ctx_->ResolveSubresource(single.Get(), 0, t.color.Get(), sub, f);
        else
            ctx_->CopySubresourceRegion(single.Get(), 0, 0, 0, 0, t.color.Get(), sub, nullptr);
        ctx_->CopyResource(staging.Get(), single.Get());
        std::vector<uint32_t> px(static_cast<size_t>(kOuterW) * kOuterH);
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return {};
        for (UINT y = 0; y < kOuterH; ++y)
            memcpy(&px[static_cast<size_t>(y) * kOuterW], static_cast<const char*>(m.pData) + y * m.RowPitch, kOuterW * 4u);
        ctx_->Unmap(staging.Get(), 0);
        return px;
    }

    // Prints the debug layer's warnings and errors; how many.
    int DebugMessages() {
        int count = 0;
        if (!info_) return 0;
        for (UINT64 i = 0, n = info_->GetNumStoredMessages(); i < n; ++i) {
            SIZE_T len = 0;
            info_->GetMessage(i, nullptr, &len);
            std::vector<char> buf(len);
            auto* m = reinterpret_cast<D3D11_MESSAGE*>(buf.data());
            if (FAILED(info_->GetMessage(i, m, &len)) || m->Severity > D3D11_MESSAGE_SEVERITY_WARNING) continue;
            if (count++ < 4) Out("    [d3d11 debug] %.*s\n", static_cast<int>(m->DescriptionByteLength), m->pDescription);
        }
        info_->ClearStoredMessages();
        return count;
    }

    ID3D11Device* Dev() const { return dev_; }
    ID3D11DeviceContext* Ctx() const { return ctx_; }

private:
    void MultiView(NvU32 views, const UINT* offsets) {
        NV_MULTIVIEW_PARAMS p = {};
        p.version = NV_MULTIVIEW_PARAMS_VER;
        p.numViews = views;
        for (NvU32 v = 0; v < NV_MULTIVIEW_MAX_SUPPORTED_VIEWS; ++v)
            p.renderTargetIndexOffset[v] = offsets && v < views ? offsets[v] : v;
        const NvAPI_Status st = NvAPI_D3D_SetMultiViewMode(ctx_, &p);
        if (st != NVAPI_OK) Out("  SetMultiViewMode(%u): %d\n", static_cast<unsigned>(views), static_cast<int>(st));
    }

    TestDevice d_;
    ID3D11Device* dev_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    ComPtr<ID3D11InfoQueue> info_;
    ComPtr<ID3D11InputLayout> layout_;
    ComPtr<ID3D11Buffer> eyeCb_, objCb_, refCb_, vb_, ib_;
    ComPtr<ID3D11RasterizerState> raster_;
    ComPtr<ID3D11ShaderResourceView> material_;
    ComPtr<ID3D11SamplerState> sampler_;
    std::vector<ObjCb> objects_[2];  // per eye as the game writes them
    UINT indices_ = 0;
    EyeCb eye_ = {};
};

struct Case {
    const char* name;
    Way way;
    UINT samples;
    UINT slices[4];   // of outer L, outer R, focus L, focus R
    UINT offsets[2];  // B: renderTargetIndexOffset of view 0 and view 1
};

bool RunCase(bool debug, const Case& c) {
    Out("[%s]\n", c.name);
    Scene s;
    if (!s.Open(debug, false)) return false;
    const bool corner = c.way == Way::Hybrid;
    Shaders ref, four;
    Target want, got;
    if (!s.MakeShaders(Way::Single, corner, true, false, ref) || !s.MakeShaders(c.way, corner, true, true, four) ||
        !s.MakeTarget(c.samples, want) || !s.MakeTarget(c.samples, got) || !s.MakeObjects(300, 72))
        return Out("  -> FAIL (setup)\n"), false;
    s.SetSlices(c.slices);
    s.Clear(want);
    s.Clear(got);
    for (int view = 0; view < 2; ++view)
        for (int eye = 0; eye < 2; ++eye) {
            const UINT slice = c.slices[view * 2 + eye];
            s.SetReferenceSlice(slice);
            s.Pass(Way::Single, ref, want, slice, eye, view, corner, true);
        }
    s.Pass(c.way, four, got, kSlices, 0, 0, corner, true, 100, c.offsets);
    const int messages = s.DebugMessages();
    static const char* const kViews[4] = {"outer L", "outer R", "focus L", "focus R"};
    bool ok = messages == 0;
    for (int v = 0; v < 4; ++v) {
        const auto a = s.Read(want, c.slices[v]), b = s.Read(got, c.slices[v]);
        if (a.empty() || b.empty()) return Out("  -> FAIL (readback)\n"), false;
        size_t covered = 0, drawn = 0, image = 0, sliceRead = 0;
        for (size_t i = 0; i < a.size(); ++i) {
            covered += a[i] != 0;
            drawn += b[i] != 0;
            image += (a[i] & 0xFFFFFF) != (b[i] & 0xFFFFFF);
            sliceRead += (a[i] >> 24) != (b[i] >> 24);
        }
        const bool pass = covered > 0 && image == 0 && sliceRead == 0;
        Out("  %s in slice %u: %zu pixels expected, %zu drawn, %zu differ in color, %zu in the slice the pixel shader reads"
            " -> %s\n", kViews[v], c.slices[v], covered, drawn, image, sliceRead, pass ? "OK" : "WRONG");
        ok = ok && pass;
    }
    Out("  -> %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

}  // namespace

int RunFourViewsTests(bool debug) {
    const Case cases[] = {
        {"A: four instances", Way::Inst4, 1, {0, 1, 2, 3}, {}},
        {"A: four instances, MSAA 8x", Way::Inst4, 8, {0, 1, 2, 3}, {}},
        {"B: an instance per eye, focus with MVR, slices 0+1 and 2+3 (offsets 0, 1)", Way::Hybrid, 1, {0, 2, 1, 3}, {0, 1}},
        {"B: slices 0+2 and 1+3 (offsets 0, 2)", Way::Hybrid, 1, {0, 1, 2, 3}, {0, 2}},
        {"B: slices 0+2 and 1+3 (offsets 0, 2), MSAA 8x", Way::Hybrid, 8, {0, 1, 2, 3}, {0, 2}},
    };
    Scene probe;
    if (!probe.Open(false, true)) return Out("No NVIDIA card with Multi-View Rendering.\n"), 1;
    int failed = 0;
    for (const Case& c : cases) failed += RunCase(debug, c) ? 0 : 1;
    Out("\nFour views in one pass: %s\n", failed ? (std::to_string(failed) + " case(s) FAILED").c_str() : "all passed");
    return failed ? 1 : 0;
}

// `percent`: of the game's size at a high resolution (0: small slices, more triangle counts).
int RunFourViewsPerf(int percent) {
    const UINT kDraws = 2000, kRounds = percent ? 60 : 100, kWarm = 20, part = static_cast<UINT>(percent);
    if (part) kOuterW = 3024 * part / 100, kOuterH = 2536 * part / 100, kFocusW = 2117 * part / 100, kFocusH = 1775 * part / 100;
    Scene s;
    if (!s.Open(false, false)) return 1;
    struct Mode {
        const char* name;
        Way way;
        int passes;
        UINT focusPercent;
        Shaders shaders;
        std::vector<double> gpu, submit;
        ULONG64 cycles = 0;
        UINT frames = 0;
        D3D11_QUERY_DATA_PIPELINE_STATISTICS work = {};  // of the latest frame
    };
    Mode modes[] = {
        {"a pass per view", Way::Single, 4, 100},
        {"today, NVIDIA: 2 passes, focus with MVR", Way::MvrPair, 2, 100},
        {"today, instancing: 2 passes x 2 instances", Way::InstPair, 2, 100},
        {"A: 1 pass x 4 instances", Way::Inst4, 1, 100},
        {"A, focus instances for 50% of the draws", Way::Inst4, 1, 50},
        {"B: 1 pass x 2 instances, focus with MVR", Way::Hybrid, 1, 100},
    };
    for (Mode& m : modes)
        if (!s.MakeShaders(m.way, UsesMvr(m.way), m.passes == 1, true, m.shaders)) return 1;
    ID3D11DeviceContext* c = s.Ctx();
    const D3D11_QUERY_DESC qd = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, qt = {D3D11_QUERY_TIMESTAMP, 0};
    const D3D11_QUERY_DESC qs = {D3D11_QUERY_PIPELINE_STATISTICS, 0};
    ComPtr<ID3D11Query> dis, a, b, stats;
    s.Dev()->CreateQuery(&qs, &stats);
    s.Dev()->CreateQuery(&qd, &dis);
    s.Dev()->CreateQuery(&qt, &a);
    s.Dev()->CreateQuery(&qt, &b);
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    Out("\nPerformance: %u draws per view, medians of %u frames; slices %u x %u, focus %u x %u\n", kDraws, kRounds - kWarm, kOuterW,
        kOuterH, kFocusW, kFocusH);
    for (const UINT samples : {1u, 2u, 4u, 8u})
        for (const UINT triangles : {18u, 288u, 1800u}) {  // the game's median draw has 284
            if (part ? triangles != 288 : samples == 2 || samples == 4) continue;
            Target t;
            if (!s.MakeTarget(samples, t) || !s.MakeObjects(kDraws, triangles)) return 1;
            for (Mode& m : modes) {
                m.gpu.clear();
                m.submit.clear();
                m.cycles = m.frames = 0;
            }
            // The modes take turns frame by frame, so the GPU's clock changes hit all of them alike.
            for (UINT f = 0; f < kRounds; ++f)
                for (size_t k = 0; k < std::size(modes); ++k) {
                    Mode& m = modes[(k + f) % std::size(modes)];
                    ULONG64 c0 = 0, c1 = 0;
                    LARGE_INTEGER q0, q1;
                    s.Clear(t);
                    QueryProcessCycleTime(GetCurrentProcess(), &c0);
                    c->Begin(dis.Get());
                    c->End(a.Get());
                    QueryPerformanceCounter(&q0);
                    const bool count = f + 1 == kRounds;  // the last frame counts, its times stay out
                    if (count) c->Begin(stats.Get());
                    const bool four = m.passes == 1;
                    for (int p = 0; p < m.passes; ++p) {
                        const int eye = p & 1, view = p >> 1;
                        const UINT pair[2] = {static_cast<UINT>(eye), static_cast<UINT>(eye) + 2}, both[2] = {0, 2};
                        const UINT slice = m.way == Way::Single ? static_cast<UINT>(view * 2 + eye) : kSlices;
                        s.Pass(m.way, m.shaders, t, slice, eye, view, UsesMvr(m.way), four, m.focusPercent, four ? both : pair);
                    }
                    QueryPerformanceCounter(&q1);
                    if (count) c->End(stats.Get());
                    c->End(b.Get());
                    c->End(dis.Get());
                    c->Flush();
                    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
                    UINT64 ta = 0, tb = 0;
                    while (c->GetData(dis.Get(), &dj, sizeof(dj), 0) == S_FALSE) Sleep(1);  // no spinning in the cycles
                    while (c->GetData(a.Get(), &ta, 8, 0) == S_FALSE) Sleep(1);
                    while (c->GetData(b.Get(), &tb, 8, 0) == S_FALSE) Sleep(1);
                    QueryProcessCycleTime(GetCurrentProcess(), &c1);
                    while (count && c->GetData(stats.Get(), &m.work, sizeof(m.work), 0) == S_FALSE) Sleep(1);
                    if (f < kWarm || count) continue;
                    m.cycles += c1 - c0;
                    ++m.frames;
                    m.submit.push_back(1000.0 * static_cast<double>(q1.QuadPart - q0.QuadPart) / static_cast<double>(freq.QuadPart));
                    if (!dj.Disjoint && dj.Frequency)
                        m.gpu.push_back(1000.0 * static_cast<double>(tb - ta) / static_cast<double>(dj.Frequency));
                }
            Out("  %ux, %u triangles per draw\n", samples, triangles);
            for (Mode& m : modes) {
                auto median = [](std::vector<double>& v) {
                    std::sort(v.begin(), v.end());
                    return v.empty() ? 0.0 : v[v.size() / 2];
                };
                Out("    %-44s GPU %6.3f ms  submit %6.3f ms  %5.2f M cycles; VS %.2f M, clipper in %.2f M, out %.2f M, PS %.2f M\n", m.name,
                    median(m.gpu), median(m.submit), static_cast<double>(m.cycles) / m.frames / 1e6, m.work.VSInvocations / 1e6,
                    m.work.CInvocations / 1e6, m.work.CPrimitives / 1e6, m.work.PSInvocations / 1e6);
            }
        }
    return 0;
}
