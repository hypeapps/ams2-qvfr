// qvfr_mvr_test --instancing: the DXBC vertex shader patch for cards without NVIDIA Multi-View Rendering
// (MvrApi::Instanced, src/dxbc/mvr_patch.h), on every NVIDIA and AMD card of the computer.
//
// RunInstancingTests draws random triangles with a vertex shader shaped like the game's (two ways out, the position
// written in parts and read back, a texture, constants, per-instance data and, in some cases, SV_InstanceID). The patched shader draws view 0 into
// slice 0 and view 1 into another slice in one draw; the reference draws each view on its own with a HLSL shader that
// applies the same matrix. The images must be equal.
//
// RunInstancingPatchDir patches a folder of compiled vertex shaders (*.dxbc of a capture), creates the results and runs
// each shader and its patch over the same random vertices and constants (read back with stream output): with the key off
// and in view 0 every output must be the original's bit by bit, in view 1 every output but the position, which must be
// the original's times the matrix.
//
// RunInstancingPerf draws a list of small meshes once per view, with instancing and, on NVIDIA, with MVR.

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
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "dxbc.h"
#include "mvr_patch.h"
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

ComPtr<ID3DBlob> Build(const std::string& src, const char* target) {
    ComPtr<ID3DBlob> code, err;
    if (FAILED(D3DCompile(src.data(), src.size(), target, nullptr, nullptr, "main", target,
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err)))
        Out("  compile failed: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
    return code;
}

ComPtr<ID3D11Buffer> MakeBuffer(ID3D11Device* dev, UINT bytes, UINT bind, const void* init) {
    const CD3D11_BUFFER_DESC d(bytes, bind);
    const D3D11_SUBRESOURCE_DATA sd = {init, 0, 0};
    ComPtr<ID3D11Buffer> b;
    dev->CreateBuffer(&d, init ? &sd : nullptr, &b);
    return b;
}

struct Random {
    uint32_t seed = 12345;
    float operator()() { return static_cast<float>((seed = seed * 1664525u + 1013904223u) >> 8) / 16777216.0f; }
};

constexpr UINT kPatchSlot = 3;  // the proxy's slot

// Reference: the same shader, then view 1's matrix as the patch applies it.
std::string SceneVs(bool reference, bool readsInstance) {
    std::string s =
        "Texture2D<float4> heightTex : register(t2); SamplerState heightSampler : register(s1);\n"
        "cbuffer Views : register(b0) { float4 R[4]; };\n";
    if (reference) s += "cbuffer Rows : register(b3) { float4 P[5]; }; cbuffer View : register(b4) { uint view; };\n";
    s += "struct O { float4 pos : SV_Position; nointerpolation float4 col : COLOR0; };\n"
         "O game(float4 p, float4 col, uint id) {\n"
         "  O o; o.col = col;\n"
         "  p.z += heightTex.SampleLevel(heightSampler, p.xy * 0.5 + 0.5, 0).x * 0.1;\n"
         "  [branch] if (id % 7 == 0) {\n"
         "    o.pos = float4(dot(R[0], p), dot(R[1], p), dot(R[2], p), dot(R[3], p));\n"
         "    return o;\n"
         "  }\n"
         "  o.pos.xy = float2(dot(R[0], p), dot(R[1], p));\n"
         "  o.col.y = o.pos.x;\n"
         "  o.pos.zw = float2(dot(R[2], p), dot(R[3], p));\n"
         "  return o;\n}\n"
         "O main(float4 p : POSITION, float4 col : COLOR0, float4 inst : INSTANCE0, uint id : SV_VertexID";
    s += readsInstance ? ", uint own : SV_InstanceID) {\n  O o = game(p + inst + float4(0, own * 0.09, 0, 0), col, id);\n"
                       : ") {\n  O o = game(p + inst, col, id);\n";
    if (reference)
        s += "  float4 q = o.pos;\n"
             "  if (view) o.pos = float4(dot(P[0], q), dot(P[1], q), dot(P[2], q), dot(P[3], q));\n";
    s += "  return o;\n}\n";
    return s;
}

const char* kScenePs =
    "float4 main(float4 pos : SV_Position, nointerpolation float4 col : COLOR0) : SV_Target { return float4(col.x, 0, 0, 1); }\n";

struct Target {
    ComPtr<ID3D11Texture2D> color, depth;
    std::vector<ComPtr<ID3D11RenderTargetView>> rtv;  // per slice, then all slices
    std::vector<ComPtr<ID3D11DepthStencilView>> dsv;
    UINT w = 0, h = 0, slices = 0, samples = 1;
};

bool MakeTarget(ID3D11Device* dev, UINT w, UINT h, UINT slices, UINT samples, Target& t) {
    t = {};
    t.w = w, t.h = h, t.slices = slices, t.samples = samples;
    const CD3D11_TEXTURE2D_DESC c(DXGI_FORMAT_R8G8B8A8_UNORM, w, h, slices, 1, D3D11_BIND_RENDER_TARGET,
                                  D3D11_USAGE_DEFAULT, 0, samples);
    const CD3D11_TEXTURE2D_DESC z(DXGI_FORMAT_D32_FLOAT, w, h, slices, 1, D3D11_BIND_DEPTH_STENCIL, D3D11_USAGE_DEFAULT, 0,
                                  samples);
    if (FAILED(dev->CreateTexture2D(&c, nullptr, &t.color)) || FAILED(dev->CreateTexture2D(&z, nullptr, &t.depth)))
        return false;
    for (UINT i = 0; i <= slices; ++i) {
        const UINT first = i < slices ? i : 0, count = i < slices ? 1 : slices;
        const CD3D11_RENDER_TARGET_VIEW_DESC r(
            samples > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D11_RTV_DIMENSION_TEXTURE2DARRAY, c.Format, 0, first,
            count);
        const CD3D11_DEPTH_STENCIL_VIEW_DESC d(
            samples > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D11_DSV_DIMENSION_TEXTURE2DARRAY, z.Format, 0, first,
            count);
        t.rtv.emplace_back();
        t.dsv.emplace_back();
        if (FAILED(dev->CreateRenderTargetView(t.color.Get(), &r, &t.rtv.back())) ||
            FAILED(dev->CreateDepthStencilView(t.depth.Get(), &d, &t.dsv.back())))
            return false;
    }
    return true;
}

std::vector<uint32_t> Read(ID3D11Device* dev, ID3D11DeviceContext* ctx, Target& t, UINT slice) {
    const DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM;
    const CD3D11_TEXTURE2D_DESC one(f, t.w, t.h, 1, 1, D3D11_BIND_RENDER_TARGET);
    const CD3D11_TEXTURE2D_DESC st(f, t.w, t.h, 1, 1, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    ComPtr<ID3D11Texture2D> single, staging;
    dev->CreateTexture2D(&one, nullptr, &single);
    dev->CreateTexture2D(&st, nullptr, &staging);
    const UINT sub = D3D11CalcSubresource(0, slice, 1);
    if (t.samples > 1)
        ctx->ResolveSubresource(single.Get(), 0, t.color.Get(), sub, f);
    else
        ctx->CopySubresourceRegion(single.Get(), 0, 0, 0, 0, t.color.Get(), sub, nullptr);
    ctx->CopyResource(staging.Get(), single.Get());
    std::vector<uint32_t> px(static_cast<size_t>(t.w) * t.h);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return {};
    for (UINT y = 0; y < t.h; ++y)
        memcpy(&px[static_cast<size_t>(y) * t.w], static_cast<const char*>(m.pData) + y * m.RowPitch, t.w * 4u);
    ctx->Unmap(staging.Get(), 0);
    return px;
}

struct Case {
    const char* name;
    UINT extraSlice;  // 0: the key is off and the draw has its own instance count
    UINT samples;
    bool corner;     // view 0 (outer) fills only the top left corner of its slice
    UINT instances;  // of the draw itself
    bool readsInstance;
};

bool RunCase(UINT vendor, bool debug, const Case& c) {
    Out("[patched VS: %s]\n", c.name);
    TestDevice device;
    if (!OpenTestDevice(device, vendor, debug)) return false;
    ID3D11Device* dev = device.dev.Get();
    ID3D11DeviceContext* ctx = device.ctx.Get();
    const auto vsCode = Build(SceneVs(false, c.readsInstance), "vs_5_0"),
               refCode = Build(SceneVs(true, c.readsInstance), "vs_5_0"),
               psCode = Build(kScenePs, "ps_5_0");
    if (!vsCode || !refCode || !psCode) return false;

    qvfr::dxbc::MvrVsPatchOptions opt;
    opt.api = qvfr::dxbc::MvrApi::Instanced;
    opt.cbSlot = kPatchSlot;
    qvfr::dxbc::MvrVsPatchInfo info;
    std::vector<uint8_t> patched;
    std::string err;
    if (!qvfr::dxbc::PatchVsForMvr(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), opt, patched, &info, &err))
        return Out("  patch failed: %s\n", err.c_str()), false;
    if (getenv("QVFR_VS_LISTING")) {
        ComPtr<ID3DBlob> dis;
        if (SUCCEEDED(D3DDisassemble(patched.data(), patched.size(), 0, nullptr, &dis)))
            Out("%s\n", static_cast<const char*>(dis->GetBufferPointer()));
    }
    ComPtr<ID3D11VertexShader> vs, ref;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11InputLayout> layouts[2];  // the draw's own, and its twin with twice the per-instance step rate
    const HRESULT hr = dev->CreateVertexShader(patched.data(), patched.size(), nullptr, &vs);
    if (FAILED(hr)) return Out("  CreateVertexShader 0x%08lX\n", static_cast<unsigned long>(hr)), false;
    if (FAILED(dev->CreateVertexShader(refCode->GetBufferPointer(), refCode->GetBufferSize(), nullptr, &ref)) ||
        FAILED(dev->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps)) ||
        !ps)
        return false;
    for (UINT k = 0; k < 2; ++k) {
        const D3D11_INPUT_ELEMENT_DESC ie[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"INSTANCE", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, k + 1}};
        if (FAILED(dev->CreateInputLayout(ie, 3, vsCode->GetBufferPointer(), vsCode->GetBufferSize(), &layouts[k])))
            return false;
    }

    Random rnd;
    std::vector<float> v;
    const int triangles = 250;
    for (int t = 0; t < triangles; ++t) {
        const float cx = rnd() * 2.2f - 1.1f, cy = rnd() * 2.2f - 1.1f;
        for (int k = 0; k < 3; ++k) {
            const float q[8] = {cx + (rnd() - 0.5f) * 0.5f, cy + (rnd() - 0.5f) * 0.5f, rnd() * 0.8f, 1,
                                static_cast<float>(1 + t) / 255.0f, 0, 0, 1};
            v.insert(v.end(), q, q + 8);
        }
    }
    const auto vb = MakeBuffer(dev, static_cast<UINT>(v.size() * 4), D3D11_BIND_VERTEX_BUFFER, v.data());
    const float inst[5][4] = {{0, 0}, {0.11f, -0.07f}, {0.22f, -0.14f}, {0.33f, -0.21f}, {0.44f, -0.28f}};
    const auto vbInst = MakeBuffer(dev, sizeof(inst), D3D11_BIND_VERTEX_BUFFER, inst);
    // A little perspective, so w differs from 1.
    const float view[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0.3f, 0.9f};
    const auto cbView = MakeBuffer(dev, sizeof(view), D3D11_BIND_CONSTANT_BUFFER, view);
    // Rows: view 1 (the focus) x' = 2.5 x + 0.2 w, y' = 2.5 y - 0.1 w, then the key.
    float rows[20] = {2.5f, 0, 0, 0.2f, 0, 2.5f, 0, -0.1f, 0, 0, 1, 0, 0, 0, 0, 1};
    const uint32_t key[2] = {c.extraSlice ? qvfr::dxbc::kMvrVsMagic : 0, c.extraSlice};
    memcpy(&rows[opt.ViewKeyRow() * 4], key, sizeof(key));
    const auto cbRows = MakeBuffer(dev, sizeof(rows), D3D11_BIND_CONSTANT_BUFFER, rows);
    std::vector<float> height(64 * 4);
    for (size_t i = 0; i < height.size(); ++i) height[i] = rnd();
    const CD3D11_TEXTURE2D_DESC td(DXGI_FORMAT_R32G32B32A32_FLOAT, 8, 8, 1, 1);
    const D3D11_SUBRESOURCE_DATA ts = {height.data(), 128, 0};
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    dev->CreateTexture2D(&td, &ts, &tex);
    dev->CreateShaderResourceView(tex.Get(), nullptr, &srv);
    const CD3D11_SAMPLER_DESC sd{CD3D11_DEFAULT()};
    ComPtr<ID3D11SamplerState> sampler;
    dev->CreateSamplerState(&sd, &sampler);
    CD3D11_RASTERIZER_DESC rd{CD3D11_DEFAULT()};
    rd.CullMode = D3D11_CULL_NONE;
    ComPtr<ID3D11RasterizerState> rs;
    dev->CreateRasterizerState(&rd, &rs);

    const UINT slices = c.extraSlice + 1 > 2 ? c.extraSlice + 1 : 2;
    Target want, got;
    if (!MakeTarget(dev, 480, 400, slices, c.samples, want) || !MakeTarget(dev, 480, 400, slices, c.samples, got))
        return false;
    // Viewport 0 for outer, viewport 1 for the focus in the top left corner of its slice.
    const CD3D11_VIEWPORT viewports[2] = {CD3D11_VIEWPORT(0.0f, 0.0f, c.corner ? 360.0f : 480.0f, c.corner ? 350.0f : 400.0f),
                                          CD3D11_VIEWPORT(0.0f, 0.0f, 300.0f, 200.0f)};
    auto setup = [&](Target& t, UINT slice, ID3D11VertexShader* shader) {
        ID3D11Buffer* buffers[2] = {vb.Get(), vbInst.Get()};
        const UINT strides[2] = {32, 16}, offsets[2] = {};
        ctx->IASetInputLayout(layouts[shader == vs.Get() && c.extraSlice ? 1 : 0].Get());
        ctx->IASetVertexBuffers(0, 2, buffers, strides, offsets);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(shader, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, cbView.GetAddressOf());
        ctx->VSSetConstantBuffers(kPatchSlot, 1, cbRows.GetAddressOf());
        ctx->VSSetShaderResources(2, 1, srv.GetAddressOf());
        ctx->VSSetSamplers(1, 1, sampler.GetAddressOf());
        ctx->PSSetShader(ps.Get(), nullptr, 0);
        ctx->RSSetState(rs.Get());
        ctx->RSSetViewports(2, viewports);
        ctx->OMSetRenderTargets(1, t.rtv[slice].GetAddressOf(), t.dsv[slice].Get());
    };
    const float zero[4] = {};
    for (Target* t : {&want, &got}) {
        ctx->ClearRenderTargetView(t->rtv[slices].Get(), zero);
        ctx->ClearDepthStencilView(t->dsv[slices].Get(), D3D11_CLEAR_DEPTH, 1, 0);
    }
    for (UINT k = 0; k < (c.extraSlice ? 2u : 1u); ++k) {
        const uint32_t which[4] = {k};
        const auto cbWhich = MakeBuffer(dev, sizeof(which), D3D11_BIND_CONSTANT_BUFFER, which);
        setup(want, k ? c.extraSlice : 0, ref.Get());
        ctx->RSSetViewports(1, &viewports[k]);
        ctx->VSSetConstantBuffers(4, 1, cbWhich.GetAddressOf());
        ctx->DrawInstanced(triangles * 3, c.instances, 0, 0);
    }
    setup(got, slices, vs.Get());
    ctx->DrawInstanced(triangles * 3, c.instances * (c.extraSlice ? 2 : 1), 0, 0);

    bool ok = true;
    for (UINT s = 0; s < slices; ++s) {
        const auto a = Read(dev, ctx, want, s), b = Read(dev, ctx, got, s);
        if (a.empty() || a.size() != b.size()) return false;
        size_t covered = 0, different = 0;
        for (size_t i = 0; i < a.size(); ++i) covered += a[i] != 0, different += a[i] != b[i];
        const bool drawn = s == 0 || s == c.extraSlice;
        Out("  slice %u: %zu pixels expected, %zu differ\n", s, covered, different);
        ok &= different == 0 && (covered > 0) == drawn;
    }
    ComPtr<ID3D11InfoQueue> info11;
    if (debug && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&info11)))) {
        for (UINT64 i = 0, n = info11->GetNumStoredMessages(); i < n; ++i) {
            SIZE_T len = 0;
            info11->GetMessage(i, nullptr, &len);
            std::vector<char> buf(len);
            auto* m = reinterpret_cast<D3D11_MESSAGE*>(buf.data());
            if (FAILED(info11->GetMessage(i, m, &len)) || m->Severity > D3D11_MESSAGE_SEVERITY_WARNING)
                continue;
            Out("    [d3d11 debug] %.*s\n", static_cast<int>(m->DescriptionByteLength), m->pDescription);
            ok = false;
        }
    }
    Out("  -> %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

// A vertex shader over random inputs, its outputs from stream output.
class Streamer {
public:
    explicit Streamer(TestDevice& d) : dev_(d.dev.Get()), ctx_(d.ctx.Get()) {
        Random rnd;
        std::vector<float> f(kVertices * 4 * 32);
        for (float& x : f) x = rnd() * 2 - 1;
        floats_ = MakeBuffer(dev_, static_cast<UINT>(f.size() * 4), D3D11_BIND_VERTEX_BUFFER, f.data());
        std::vector<uint32_t> u(f.size());
        for (uint32_t& x : u) x = static_cast<uint32_t>(rnd() * 4);
        uints_ = MakeBuffer(dev_, static_cast<UINT>(u.size() * 4), D3D11_BIND_VERTEX_BUFFER, u.data());
        f.resize(4096 * 4);
        for (float& x : f) x = rnd() * 2 - 1;
        constants_ = MakeBuffer(dev_, 65536, D3D11_BIND_CONSTANT_BUFFER, f.data());
        float rows[20];
        memcpy(rows, kRows, sizeof(kRows));
        const uint32_t key[4] = {qvfr::dxbc::kMvrVsMagic, 1};
        memcpy(rows + 16, key, sizeof(key));
        rows_ = MakeBuffer(dev_, sizeof(rows), D3D11_BIND_CONSTANT_BUFFER, rows);
        const CD3D11_BUFFER_DESC so(kBytes, D3D11_BIND_STREAM_OUTPUT);
        const CD3D11_BUFFER_DESC st(kBytes, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
        dev_->CreateBuffer(&so, nullptr, &out_);
        dev_->CreateBuffer(&st, nullptr, &staging_);
    }

    // View 1 of the patch.
    static constexpr float kRows[16] = {2.5f, 0, 0, 0.2f, 0, 2.5f, 0, -0.1f, 0, 0, 1, 0, 0, 0, 0, 1};

    // The outputs named by `outputs` (the original shader's signature) of kVertices vertices, with `twoViews` of view 0 and
    // view 1 of each of the draw's kInstances instances (the patch's rows in its slot); empty: failed. `position`:
    // SV_Position's offset.
    std::vector<uint8_t> Run(const std::vector<uint8_t>& code, const std::vector<qvfr::dxbc::SigElement>& inputs,
                             const std::vector<qvfr::dxbc::SigElement>& outputs, bool twoViews, UINT* position = nullptr) {
        std::vector<D3D11_SO_DECLARATION_ENTRY> decl;
        UINT stride = 0;
        for (const auto& e : outputs) {
            const BYTE n = static_cast<BYTE>(e.mask & 8 ? 4 : e.mask & 4 ? 3 : e.mask & 2 ? 2 : 1);
            const BYTE first = static_cast<BYTE>(e.mask & 1 ? 0 : e.mask & 2 ? 1 : e.mask & 4 ? 2 : 3);
            if (stride + (n - first) * 4u > 512) break;  // 128 components at most
            if (position && e.systemValue == 1) *position = stride;
            decl.push_back({0, e.name.c_str(), e.semanticIndex, 0, static_cast<BYTE>(n - first), 0});
            stride += (n - first) * 4u;
        }
        ComPtr<ID3D11GeometryShader> gs;
        ComPtr<ID3D11VertexShader> vs;
        if (FAILED(dev_->CreateVertexShader(code.data(), code.size(), nullptr, &vs)) ||
            FAILED(dev_->CreateGeometryShaderWithStreamOutput(code.data(), code.size(), decl.data(),
                                                              static_cast<UINT>(decl.size()), &stride, 1,
                                                              D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &gs)))
            return {};
        std::vector<D3D11_INPUT_ELEMENT_DESC> ie;
        for (const auto& e : inputs) {
            if (e.systemValue) continue;
            const bool isFloat = e.componentType == 3;
            ie.push_back({e.name.c_str(), e.semanticIndex,
                          isFloat                ? DXGI_FORMAT_R32G32B32A32_FLOAT
                          : e.componentType == 1 ? DXGI_FORMAT_R32G32B32A32_UINT
                                                 : DXGI_FORMAT_R32G32B32A32_SINT,
                          isFloat ? 0u : 1u, static_cast<UINT>(ie.size() * 16), D3D11_INPUT_PER_VERTEX_DATA, 0});
        }
        ComPtr<ID3D11InputLayout> layout;
        if (!ie.empty() &&
            FAILED(dev_->CreateInputLayout(ie.data(), static_cast<UINT>(ie.size()), code.data(), code.size(), &layout)))
            return {};
        ctx_->ClearState();
        ID3D11Buffer* vb[2] = {floats_.Get(), uints_.Get()};
        const UINT strides[2] = {512, 512}, offsets[2] = {}, zero = 0;
        ctx_->IASetVertexBuffers(0, 2, vb, strides, offsets);
        ctx_->IASetInputLayout(layout.Get());
        ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
        ID3D11Buffer* cbs[14];
        std::fill(std::begin(cbs), std::end(cbs), constants_.Get());
        if (twoViews) cbs[kPatchSlot] = rows_.Get();
        ctx_->VSSetConstantBuffers(0, 14, cbs);
        ctx_->VSSetShader(vs.Get(), nullptr, 0);
        ctx_->GSSetShader(gs.Get(), nullptr, 0);
        const std::vector<uint8_t> clear(kBytes, 0xCD);
        ctx_->UpdateSubresource(out_.Get(), 0, nullptr, clear.data(), 0, 0);
        ctx_->SOSetTargets(1, out_.GetAddressOf(), &zero);
        const UINT instances = kInstances * (twoViews ? 2 : 1);
        ctx_->DrawInstanced(kVertices, instances, 0, 0);
        ctx_->SOSetTargets(0, nullptr, nullptr);
        ctx_->CopyResource(staging_.Get(), out_.Get());
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &m))) return {};
        std::vector<uint8_t> r(static_cast<const uint8_t*>(m.pData), static_cast<const uint8_t*>(m.pData) + stride * kVertices * instances);
        ctx_->Unmap(staging_.Get(), 0);
        return r;
    }

    static constexpr UINT kVertices = 48, kInstances = 3;

private:
    static constexpr UINT kBytes = kVertices * 512 * kInstances * 2;
    ID3D11Device* dev_;
    ID3D11DeviceContext* ctx_;
    ComPtr<ID3D11Buffer> floats_, uints_, constants_, rows_, out_, staging_;
};

std::vector<qvfr::dxbc::SigElement> Signature(const std::vector<uint8_t>& code, const char* fourcc) {
    std::vector<qvfr::dxbc::Chunk> chunks;
    std::vector<qvfr::dxbc::SigElement> sig;
    std::string err;
    if (!qvfr::dxbc::Parse(code.data(), code.size(), chunks, &err)) return sig;
    const auto* c = qvfr::dxbc::Find(chunks, qvfr::dxbc::FourCC(fourcc[0], fourcc[1], fourcc[2], fourcc[3]));
    if (c) qvfr::dxbc::ReadSignature(*c, sig, &err);
    return sig;
}

// Small meshes with shared vertices, `draws` per view, each with its own constant buffer update like the game's.
struct Bench {
    static constexpr UINT kW = 1024, kH = 896, kDraws = 2000, kRounds = 100;

    struct Mode {
        const char* name;
        enum Kind { OneView, Passes, Instancing, Mvr } kind;
        UINT focusPercent;  // of the draws that are in view 1
        std::vector<double> gpu;
        ULONG64 cycles = 0;  // the whole process, the driver's threads included
        UINT frames = 0;
    };

    TestDevice d;
    bool nvidia = false;
    Target target;
    ComPtr<ID3D11VertexShader> plain, instanced, mvr;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11Buffer> vb, ib, object, views[2], rows, mvrRows;
    ComPtr<ID3D11RasterizerState> raster;
    UINT indices = 0;

    bool Open(UINT vendor) {
        if (!OpenTestDevice(d, vendor, false, true)) return false;
        const auto vs = Build(
            "cbuffer View : register(b0) { float4 R[4]; }; cbuffer Object : register(b1) { float4 offset; };\n"
            "struct O { float4 pos : SV_Position; float4 col : COLOR0; float4 uv : TEXCOORD0; };\n"
            "O main(float4 p : POSITION) { O o; float4 q = p + offset;\n"
            "  o.pos = float4(dot(R[0], q), dot(R[1], q), dot(R[2], q), dot(R[3], q)); o.col = p; o.uv = q; return o; }\n",
            "vs_5_0");
        const auto pix = Build("float4 main(float4 pos : SV_Position, float4 col : COLOR0, float4 uv : TEXCOORD0) : SV_Target"
                               " { return frac(col + uv); }\n", "ps_5_0");
        if (!vs || !pix || !MakeTarget(d.dev.Get(), kW, kH, 2, 1, target)) return false;
        const D3D11_INPUT_ELEMENT_DESC ie = {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
        d.dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &plain);
        d.dev->CreatePixelShader(pix->GetBufferPointer(), pix->GetBufferSize(), nullptr, &ps);
        d.dev->CreateInputLayout(&ie, 1, vs->GetBufferPointer(), vs->GetBufferSize(), &layout);
        qvfr::dxbc::MvrVsPatchOptions opt;
        opt.api = qvfr::dxbc::MvrApi::Instanced;
        std::vector<uint8_t> code;
        std::string err;
        if (!qvfr::dxbc::PatchVsForMvr(vs->GetBufferPointer(), vs->GetBufferSize(), opt, code, nullptr, &err) ||
            FAILED(d.dev->CreateVertexShader(code.data(), code.size(), nullptr, &instanced)))
            return Out("  instancing patch: %s\n", err.c_str()), false;
        NV_QUERY_MULTIVIEW_SUPPORT_PARAMS q = {};
        q.version = NV_QUERY_MULTIVIEW_SUPPORT_PARAMS_VER;
        nvidia = vendor == kVendorNvidia && NvAPI_Initialize() == NVAPI_OK &&
                 NvAPI_D3D_QueryMultiViewSupport(d.dev.Get(), &q) == NVAPI_OK && q.bMultiViewSupported;
        if (nvidia) {  // as the proxy patches it
            opt.api = qvfr::dxbc::MvrApi::Nvapi;
            opt.clip = opt.view0 = true;
            if (!qvfr::dxbc::PatchVsForMvr(vs->GetBufferPointer(), vs->GetBufferSize(), opt, code, nullptr, &err)) return false;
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
            if (NvAPI_D3D11_CreateVertexShaderEx(d.dev.Get(), code.data(), code.size(), nullptr, &args, &mvr) != NVAPI_OK)
                return Out("  CreateVertexShaderEx failed\n"), false;
        }
        const float eye[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        views[0] = MakeBuffer(d.dev.Get(), sizeof(eye), D3D11_BIND_CONSTANT_BUFFER, eye);
        views[1] = MakeBuffer(d.dev.Get(), sizeof(eye), D3D11_BIND_CONSTANT_BUFFER, Streamer::kRows);
        float r[20];
        memcpy(r, Streamer::kRows, 64);
        const uint32_t key[4] = {qvfr::dxbc::kMvrVsMagic, 1};
        memcpy(r + 16, key, sizeof(key));
        rows = MakeBuffer(d.dev.Get(), sizeof(r), D3D11_BIND_CONSTANT_BUFFER, r);
        // MVR has one viewport: the corner is in view 1's matrix, its edges are clip planes.
        const float f = 5 / 8.0f, sx = f * 2.5f, ox = f * 1.2f - 1, sy = f * 2.5f, oy = f * -1.1f + 1;
        const float m[17][4] = {{sx, 0, 0, ox}, {0, sy, 0, oy}, {0, 0, 1, 0}, {0, 0, 0, 1},
                                {-sx, 0, 0, 2 * f - 1 - ox}, {0, sy, 0, oy - (1 - 2 * f)}, {0, 0, 0, 1}, {0, 0, 0, 1}};
        mvrRows = MakeBuffer(d.dev.Get(), sizeof(m), D3D11_BIND_CONSTANT_BUFFER, m);
        const CD3D11_BUFFER_DESC od(16, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
        d.dev->CreateBuffer(&od, nullptr, &object);
        CD3D11_RASTERIZER_DESC rd{CD3D11_DEFAULT()};
        rd.CullMode = D3D11_CULL_NONE;
        d.dev->CreateRasterizerState(&rd, &raster);
        return plain && ps && layout && object && raster;
    }

    void Mesh(UINT triangles) {
        Random rnd;
        const uint32_t n = static_cast<uint32_t>(std::sqrt(triangles / 2.0) + 0.5);
        std::vector<float> v;
        std::vector<uint32_t> idx;
        for (uint32_t y = 0; y <= n; ++y)
            for (uint32_t x = 0; x <= n; ++x)
                v.insert(v.end(), {-0.9f + 0.06f * x / n, -0.9f + 0.06f * y / n, 0.3f + 0.3f * rnd(), 1});
        for (uint32_t y = 0; y < n; ++y)
            for (uint32_t x = 0; x < n; ++x) {
                const uint32_t a = y * (n + 1) + x, b = a + n + 1;
                idx.insert(idx.end(), {a, b, a + 1, a + 1, b, b + 1});
            }
        indices = static_cast<UINT>(idx.size());
        vb = MakeBuffer(d.dev.Get(), static_cast<UINT>(v.size() * 4), D3D11_BIND_VERTEX_BUFFER, v.data());
        ib = MakeBuffer(d.dev.Get(), static_cast<UINT>(idx.size() * 4), D3D11_BIND_INDEX_BUFFER, idx.data());
    }

    void Frame(const Mode& m) {
        ID3D11DeviceContext* c = d.ctx.Get();
        const UINT stride = 16, offset = 0;
        c->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &offset);
        c->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R32_UINT, 0);
        c->IASetInputLayout(layout.Get());
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetConstantBuffers(1, 1, object.GetAddressOf());
        c->PSSetShader(ps.Get(), nullptr, 0);
        c->RSSetState(raster.Get());
        const bool passes = m.kind <= Mode::Passes;
        c->VSSetShader(passes ? plain.Get() : m.kind == Mode::Mvr ? mvr.Get() : instanced.Get(), nullptr, 0);
        c->VSSetConstantBuffers(kPatchSlot, 1, m.kind == Mode::Mvr ? mvrRows.GetAddressOf() : rows.GetAddressOf());
        const CD3D11_VIEWPORT vps[2] = {CD3D11_VIEWPORT(0.0f, 0.0f, float(kW), float(kH)),
                                        CD3D11_VIEWPORT(0.0f, 0.0f, kW * 0.625f, kH * 0.625f)};
        if (m.kind == Mode::Mvr) MultiView(2);
        for (UINT v = 0; v < (m.kind == Mode::Passes ? 2u : 1u); ++v) {
            c->RSSetViewports(m.kind == Mode::Instancing ? 2 : 1, &vps[v]);
            c->VSSetConstantBuffers(0, 1, views[v].GetAddressOf());
            const UINT slice = passes ? v : 2;  // 2: all
            c->OMSetRenderTargets(1, target.rtv[slice].GetAddressOf(), target.dsv[slice].Get());
            for (UINT i = 0; i < kDraws; ++i) {
                const bool inFocus = i * 37 % 100 < m.focusPercent;
                if (v == 1 && !inFocus) continue;
                D3D11_MAPPED_SUBRESOURCE map;
                if (SUCCEEDED(c->Map(object.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
                    const float o[4] = {(i * 7 % 41) * 0.043f, (i * 11 % 43) * 0.041f, 0, 0};
                    memcpy(map.pData, o, sizeof(o));
                    c->Unmap(object.Get(), 0);
                }
                if (m.kind == Mode::Instancing)
                    c->DrawIndexedInstanced(indices, inFocus ? 2 : 1, 0, 0, 0);
                else
                    c->DrawIndexed(indices, 0, 0);
            }
        }
        if (m.kind == Mode::Mvr) MultiView(1);
    }

    void MultiView(NvU32 count) {
        NV_MULTIVIEW_PARAMS p = {};
        p.version = NV_MULTIVIEW_PARAMS_VER;
        p.numViews = count;
        for (NvU32 v = 0; v < NV_MULTIVIEW_MAX_SUPPORTED_VIEWS; ++v) p.renderTargetIndexOffset[v] = v;
        NvAPI_D3D_SetMultiViewMode(d.ctx.Get(), &p);
    }

    void Run() {
        ID3D11DeviceContext* c = d.ctx.Get();
        const D3D11_QUERY_DESC qd = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, qt = {D3D11_QUERY_TIMESTAMP, 0};
        ComPtr<ID3D11Query> dis, a, b;
        d.dev->CreateQuery(&qd, &dis);
        d.dev->CreateQuery(&qt, &a);
        d.dev->CreateQuery(&qt, &b);
        for (const UINT triangles : {18u, 128u, 450u, 1800u}) {
            Mesh(triangles);
            std::vector<Mode> modes = {{"one view", Mode::OneView, 0},
                                       {"a pass per view", Mode::Passes, 100},
                                       {"a pass per view, 50% of the draws in view 1", Mode::Passes, 50},
                                       {"instancing", Mode::Instancing, 100},
                                       {"instancing, 50% of the draws in view 1", Mode::Instancing, 50}};
            if (nvidia) modes.push_back({"NVIDIA MVR", Mode::Mvr, 100});
            // The modes take turns frame by frame, so the GPU's clock changes hit all of them alike.
            for (UINT f = 0; f < kRounds; ++f)
                for (size_t k = 0; k < modes.size(); ++k) {
                    Mode& m = modes[(k + f) % modes.size()];
                    ULONG64 c0 = 0, c1 = 0;
                    const float zero[4] = {};
                    c->ClearRenderTargetView(target.rtv[2].Get(), zero);
                    c->ClearDepthStencilView(target.dsv[2].Get(), D3D11_CLEAR_DEPTH, 1, 0);
                    QueryProcessCycleTime(GetCurrentProcess(), &c0);
                    c->Begin(dis.Get());
                    c->End(a.Get());
                    Frame(m);
                    c->End(b.Get());
                    c->End(dis.Get());
                    c->Flush();
                    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
                    UINT64 ta = 0, tb = 0;
                    while (c->GetData(dis.Get(), &dj, sizeof(dj), 0) == S_FALSE) Sleep(1);  // no spinning in the cycles
                    while (c->GetData(a.Get(), &ta, 8, 0) == S_FALSE) Sleep(1);
                    while (c->GetData(b.Get(), &tb, 8, 0) == S_FALSE) Sleep(1);
                    QueryProcessCycleTime(GetCurrentProcess(), &c1);
                    if (f < kRounds / 5) continue;  // warm-up
                    m.cycles += c1 - c0;
                    ++m.frames;
                    if (!dj.Disjoint && dj.Frequency)
                        m.gpu.push_back(1000.0 * static_cast<double>(tb - ta) / static_cast<double>(dj.Frequency));
                }
            Out("  %u triangles per draw\n", triangles);
            for (Mode& m : modes) {
                std::sort(m.gpu.begin(), m.gpu.end());
                Out("    %-44s GPU %7.3f ms  %5.2f M cycles\n", m.name, m.gpu.empty() ? 0.0 : m.gpu[m.gpu.size() / 2],
                    static_cast<double>(m.cycles) / m.frames / 1e6);
            }
        }
    }
};

}  // namespace

int RunInstancingTests(bool debug) {
    const Case cases[] = {
        {"slices 0 and 1", 1, 1, false, 1, false},
        {"slices 0 and 1, MSAA", 1, 8, false, 1, false},
        {"slices 0 and 2", 2, 1, false, 1, false},
        {"outer in the corner of its slice", 1, 1, true, 1, false},
        {"outer in the corner, slices 0 and 2, MSAA", 2, 8, true, 1, false},
        {"a draw with 5 instances of its own", 1, 1, false, 5, false},
        {"a draw with 5 instances, the shader reads SV_InstanceID", 1, 1, false, 5, true},
        {"key off", 0, 1, false, 1, false},
        {"key off, 5 instances, the shader reads SV_InstanceID, MSAA", 0, 8, true, 5, true},
    };
    int failed = 0, cards = 0;
    for (const UINT vendor : {kVendorNvidia, kVendorAmd}) {
        TestDevice probe;
        if (!OpenTestDevice(probe, vendor, false, true)) continue;
        ++cards;
        if (!probe.anyShaderSlice) {
            ++failed;
            continue;
        }
        for (const Case& c : cases) failed += RunCase(vendor, debug, c) ? 0 : 1;
    }
    Out("\nPatched vertex shader cases with instancing, %d card(s): %s\n", cards,
        failed ? (std::to_string(failed) + " FAILED").c_str() : "all passed");
    return failed || !cards ? 1 : 0;
}

int RunInstancingPerf() {
    Out("\nPerformance: %u draws per view, medians of %u frames\n", Bench::kDraws, Bench::kRounds * 4 / 5);
    for (const UINT vendor : {kVendorNvidia, kVendorAmd}) {
        Bench b;
        if (b.Open(vendor)) b.Run();
    }
    return 0;
}

int RunInstancingPatchDir(const std::string& dir, bool verbose) {
    namespace fs = std::filesystem;
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(dir))
        if (e.path().extension() == ".dxbc") files.push_back(e.path());
    std::sort(files.begin(), files.end());
    bool ok = true;
    for (const UINT vendor : {kVendorNvidia, kVendorAmd}) {
        TestDevice d;
        if (!OpenTestDevice(d, vendor, false, true)) continue;
        Streamer run(d);
        int vertex = 0, created = 0, off = 0, view0 = 0, view1 = 0, notRun = 0;
        double worst = 0;
        std::map<std::string, int> refused;
        for (const auto& f : files) {
            std::ifstream in(f, std::ios::binary);
            const std::vector<uint8_t> code((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            ComPtr<ID3D11VertexShader> vs;
            if (FAILED(d.dev->CreateVertexShader(code.data(), code.size(), nullptr, &vs))) continue;  // not a VS
            ++vertex;
            qvfr::dxbc::MvrVsPatchOptions opt;
            opt.api = qvfr::dxbc::MvrApi::Instanced;
            opt.cbSlot = kPatchSlot;
            std::vector<uint8_t> patched;
            std::string err;
            if (!qvfr::dxbc::PatchVsForMvr(code.data(), code.size(), opt, patched, nullptr, &err)) {
                ++refused[err];
                continue;
            }
            vs.Reset();
            const std::string name = f.filename().string();
            const HRESULT hr = d.dev->CreateVertexShader(patched.data(), patched.size(), nullptr, &vs);
            if (FAILED(hr)) {
                Out("  %s: CreateVertexShader of the patch 0x%08lX\n", name.c_str(), static_cast<unsigned long>(hr));
                continue;
            }
            ++created;
            const auto inputs = Signature(code, "ISGN"), outputs = Signature(code, "OSGN");
            UINT at = 0;
            const auto a = run.Run(code, inputs, outputs, false, &at), b = run.Run(patched, inputs, outputs, false),
                       t = run.Run(patched, inputs, outputs, true);
            if (a.empty() || b.size() != a.size() || t.size() != 2 * a.size()) {
                ++notRun;
                if (verbose) Out("  %s: not run\n", name.c_str());
                continue;
            }
            off += a == b;
            const size_t instance = a.size() / Streamer::kInstances, stride = instance / Streamer::kVertices;
            bool same0 = true, same = true;
            for (UINT i = 0; i < Streamer::kInstances; ++i)
                same0 = same0 && !memcmp(&a[i * instance], &t[2 * i * instance], instance);
            view0 += same0;
            // View 1: the position is the matrix times the original's, the rest is the original's.
            for (UINT v = 0; v < Streamer::kVertices * Streamer::kInstances; ++v) {
                const UINT i = v / Streamer::kVertices;
                const uint8_t* o = &a[v * stride];
                const uint8_t* n = &t[(i + 1) * instance + v * stride];
                same = same && !memcmp(o, n, at) && !memcmp(o + at + 16, n + at + 16, stride - at - 16);
                float p[4], q[4];
                memcpy(p, o + at, 16);
                memcpy(q, n + at, 16);
                for (int k = 0; k < 4; ++k) {
                    double want = 0, size = 1e-30;
                    for (int j = 0; j < 4; ++j) {
                        want += static_cast<double>(Streamer::kRows[k * 4 + j]) * p[j];
                        size += std::fabs(static_cast<double>(Streamer::kRows[k * 4 + j]) * p[j]);
                    }
                    if (!std::isfinite(want)) continue;
                    worst = std::max(worst, std::fabs(q[k] - want) / size);
                }
            }
            view1 += same;
        }
        Out("  %d vertex shaders, %d patched and created, %d not run; original outputs with the key off %d, in view 0 %d, in "
            "view 1 but the position %d; largest relative error of view 1's position %.2g\n",
            vertex, created, notRun, off, view0, view1, worst);
        for (const auto& [why, n] : refused) Out("  refused %d: %s\n", n, why.c_str());
        ok = ok && vertex && off == vertex && view0 == vertex && view1 == vertex && worst < 1e-6;
    }
    return ok ? 0 : 1;
}
