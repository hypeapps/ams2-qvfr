// --mvr-pass: gate B8 (mvr_pass.h) on a real D3D11 device, without the game and without SteamVR (NVIDIA with
// Multi-View Rendering only; elsewhere the test reports a skip).
// Hooks on the context's OMSetRenderTargets, ClearRenderTargetView and ClearDepthStencilView call the module the way
// quad's and the clones' detours do; the module hooks VSSetShader and VSSetConstantBuffers itself. Fake tasks
// (vtables: Execute at +0x48, Finish at +0x38) stand for the engine's:
// - outer L's CPhase1Render: clears the targets CBeginEye bound (color, linear depth, depth), binds them again, clears
//   VS slots 0-3 (slot 3 must get the module's buffer back), draws a grid of quads at three depths with outer's
//   projection (a patched VS, with outer's TAA jitter) and one quad with a VS the patch refuses, then the tail: a mask
//   at 1/4 size from the linear depth (through the game's own view of it), then Finish;
// - focus L's CPhase1BuildCommandThread and CPhase1Render: count their runs (the module must skip both).
// Fake clones (focus size) stand for the clones module; the jitter function gives the engine's projection offset.
// Checks:
// - outer: the game's color, linear depth, depth and mask equal the same pass drawn without MVR (the mask reads the
//   linear depth after slice 0 went back); the refused VS's quad only there; VS slot 3 back to the game's binding;
// - focus: both tasks skipped, the clones hold the grid as drawn straight with the focus projection and focus's own
//   jitter (color, linear depth, depth; edge pixels may round differently) and the mask as outer's read in the
//   focus window (bilinear, computed on the CPU);
// - the module's counters and the debug layer.
// B20 K2, the corner layout (last frame): outer smaller than the game's size draws into fake outer clones (56 x 40), focus
// at the game's size (96 x 80) has no clones and draws into the game's targets. Outer's clones must equal outer's pass
// drawn without MVR (the refused VS's quad too), the game's targets focus's own pass (as above) and its mask outer's read
// in the window; viewports at outer's size become the slices' (an RSSetViewports hook calls the module as the clones'
// does).
// S2.2 (DLSS SR in quad views), three more frames as the last: the same with outer's scene clones and fake focus scene
// clones at render sizes (R_o < R_f, R_o >= R_f where the slices are outer's own size, and mixed per axis); the slices
// are the larger render size per axis, focus's jitter is over its render size.
// B20 K5b (mvr_gbuffer_slices), two more frames in the corner layout without SR: on the game's single textures the pass
// asks for its two colors as three-slice arrays (not the depth); then the colors are such arrays whose slices 1 and 2
// are focus L's and focus R's clones (the fake clones module's IsArray and FocusSlice). Outer L's pass, outer R's (focus
// R's window moved), the focus groups: outer's clones as without MVR, slice 1 untouched by outer R's pass, slices 1 and 2
// and the depth (the game's: focus at the game's size) as each focus's own pass.
// The texture mip bias (samplers.h, last frames): outer L's group at -2, focus at -1. Every draw of the MVR part has
// focus's -1 (targets bound before the task or in it), the mask after it, the rest of outer's group and outer's pass
// without MVR have outer's -2, focus's own pass has -1; a change of the bias between frames holds in the next one. With
// outer at -1 and focus at -2 the MVR part keeps outer's weaker -1.
// MVR's slots (after the first frame): outer's pass draws its quad with a VS that declares VS constant buffer 3 itself
// (refused by the patch, mvrvs::SlotClash); MVR must be off from the next frame start. Then back on for the next frames.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "hooks.h"
#include "mip_bias_probe.h"
#include "mvr_pass.h"
#include "mvr_vs.h"
#include "smoke_device.h"
#include "sun_fx.h"

using Microsoft::WRL::ComPtr;

namespace {

const char kHlsl[] = R"(
cbuffer Cam : register(b0) { row_major float4x4 proj; };
struct VsOut { float4 pos : SV_Position; float3 vp : VIEWPOS; };
VsOut Corner(uint q, uint k) {
    const float2 c[6] = {float2(0, 0), float2(1, 0), float2(0, 1), float2(0, 1), float2(1, 0), float2(1, 1)};
    uint qx = q % 6, qy = q / 6;
    float z = 2.0 + (float)((qx + 2 * qy) % 3) * 0.75 + c[k].x * 0.3;  // tilted: a depth slope for the bias check
    float2 t = float2(-1.2, -1.0) + (float2(qx, qy) + c[k] * 0.9) * 0.4;
    VsOut o;
    o.vp = float3(t * z, z);
    o.pos = mul(float4(o.vp, 1), proj);
    return o;
}
VsOut VS(uint id : SV_VertexID) { return Corner(id / 6, id % 6); }
// The quad's number from the draw's own instance number (from 0 in every draw) and from per-instance data (from the
// draw's first instance): both views must get the same ones.
VsOut VSInst(uint id : SV_VertexID, uint inst : SV_InstanceID, uint quad : QUAD) {
    return Corner((quad + inst + 10 * (quad / 10)) / 2, id % 6);
}
struct PsOut { float4 color : SV_Target0; float lin : SV_Target1; };
PsOut PS(VsOut i) {
    PsOut o;
    o.color = float4(frac(i.vp.x * 2.0), frac(i.vp.y * 2.0), i.vp.z / 5.0, 1);
    o.lin = i.vp.z;
    return o;
}
// What the patch refuses: clip distances of its own, by instancing an array slice of its own.
#ifdef INSTANCING
#define OWN uint own : SV_RenderTargetArrayIndex
#define OWN_VALUE 0
#else
#define OWN float4 own : SV_ClipDistance0
#define OWN_VALUE float4(1, 1, 1, 1)
#endif
struct ClipOut { float4 pos : SV_Position; float3 vp : VIEWPOS; OWN; };
ClipOut VSClip(uint id : SV_VertexID) {
    float2 uv = float2(id & 1, id >> 1);
    ClipOut o;
    o.pos = float4(lerp(-0.2, 0.2, uv.x), lerp(0.2, -0.2, uv.y), 0.0, 1);
    o.vp = float3(0, 0, 0);
    o.own = OWN_VALUE;
    return o;
}
cbuffer Own3 : register(b3) { float4 own; };
VsOut VSSlot3(uint id : SV_VertexID) {
    float2 uv = float2(id & 1, id >> 1);
    VsOut o;
    o.pos = float4(lerp(-0.2, 0.2, uv.x), lerp(0.2, -0.2, uv.y), own.x, 1);
    o.vp = float3(0, 0, 1);
    return o;
}
PsOut PSMagenta(ClipOut i) {
    PsOut o;
    o.color = float4(1, 0, 1, 1);
    o.lin = 0.5;
    return o;
}
float4 VSFull(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
Texture2D<float> lin : register(t0);
float PSMask(float4 pos : SV_Position) : SV_Target {
    float z = lin.Load(int3(int2(pos.xy) * 4 + 1, 0));
    return z > 50 ? 1.0 : z * 0.1;
}
)";

constexpr UINT kW = 96, kH = 80, kFW = 64, kFH = 48;
constexpr UINT kOW = 56, kOH = 40;  // B20 K2: outer's clones in the corner layout
constexpr UINT kMW = kW / 4, kMH = kH / 4, kFMW = kFW / 4, kFMH = kFH / 4;
constexpr UINT kQuads = 30;
// Focus window in outer NDC (x right, y up).
constexpr double kX0 = -0.6, kX1 = 0.3, kY0 = -0.2, kY1 = 0.7;
const float kJitter[2] = {0.4f, -0.3f};  // the engine's projection offset (NDC = offset / render size)
// Exact in RGBA8.
const float kClear[4] = {25 / 255.0f, 51 / 255.0f, 76 / 255.0f, 1.0f};
const float kGarbage[4] = {1, 1, 0, 1};
const float kFar[4] = {100, 100, 100, 100};
constexpr uint32_t kMagenta = 0xFFFF00FFu;

ComPtr<ID3DBlob> Compile(const char* entry, const char* target) {
    ComPtr<ID3DBlob> code, err;
    const D3D_SHADER_MACRO inst[] = {{"INSTANCING", "1"}, {}};
    if (FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, "mvr_pass_smoke", g_smokeInstancing ? inst : nullptr, nullptr, entry, target,
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err))) {
        printf("D3DCompile %s: %s\n", entry, err ? (const char*)err->GetBufferPointer() : "?");
        return nullptr;
    }
    return code;
}

// Row vectors, z forward: tangents [-1, 1] in x and y to NDC, near 0.5, far 100.
void OuterProj(float m[16]) {
    memset(m, 0, 16 * sizeof(float));
    const float n = 0.5f, f = 100.0f;
    m[0] = 1;
    m[5] = 1;
    m[10] = f / (f - n);
    m[11] = 1;
    m[14] = -n * f / (f - n);
}

// The focus projection from the outer one, as quad's FocusEyeData: columns x and y get x' = sx x + ox w.
void FocusProj(const float o[16], double sx, double ox, double sy, double oy, float m[16]) {
    memcpy(m, o, 16 * sizeof(float));
    for (int i = 0; i < 4; ++i) {
        m[i * 4 + 0] = (float)(sx * o[i * 4 + 0] + ox * o[i * 4 + 3]);
        m[i * 4 + 1] = (float)(sy * o[i * 4 + 1] + oy * o[i * 4 + 3]);
    }
}

// The engine's jitter: NDC offset (jx, jy) added per unit of w (row 2 holds z_view = w).
void Jitter(float m[16], double jx, double jy) {
    m[8] += (float)jx;
    m[9] += (float)jy;
}

struct Targets {
    ComPtr<ID3D11Texture2D> color, lin, depth, mask;
    ComPtr<ID3D11RenderTargetView> colorRtv, linRtv, maskRtv;
    ComPtr<ID3D11ShaderResourceView> linSrv;
    ComPtr<ID3D11DepthStencilView> dsv;
};

struct Scene {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ComPtr<ID3D11VertexShader> vs, vsClip, vsFull, vsSlot3, vsInst;
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11Buffer> quadIds, indices;
    ComPtr<ID3D11PixelShader> ps, psMagenta, psMask;
    ComPtr<ID3D11Buffer> camOuter, camFocus;
    Targets game, focus;  // the game's (outer size) and the fake focus clones
    ComPtr<ID3D11DepthStencilState> ds;
    ComPtr<ID3D11RasterizerState> rs;
};
Scene g_s;

using OMSetRenderTargetsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                                      ID3D11DepthStencilView*);
using ClearRtvFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT[4]);
using ClearDsvFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
using RSSetViewportsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
RSSetViewportsFn o_vp = nullptr;
OMSetRenderTargetsFn o_om = nullptr;
ClearRtvFn o_clearRtv = nullptr;
ClearDsvFn o_clearDsv = nullptr;

void STDMETHODCALLTYPE D_OM(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv,
                            ID3D11DepthStencilView* dsv) {
    ID3D11RenderTargetView* mr[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* md = nullptr;
    if (n <= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT && qvfr::mvrpass::MapTargets(c, n, rtv, dsv, mr, &md)) {
        rtv = mr;
        dsv = md;
    }
    o_om(c, n, rtv, dsv);
}
void STDMETHODCALLTYPE D_Vp(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* vps) {
    D3D11_VIEWPORT m[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    if (vps && n && n <= D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE) {
        memcpy(m, vps, n * sizeof(D3D11_VIEWPORT));
        if (qvfr::mvrpass::MapViewports(c, n, m)) vps = m;
    }
    o_vp(c, n, vps);
}
void STDMETHODCALLTYPE D_ClearRtv(ID3D11DeviceContext* c, ID3D11RenderTargetView* v, const FLOAT col[4]) {
    o_clearRtv(c, qvfr::mvrpass::MapClear(c, v, col), col);
}
void STDMETHODCALLTYPE D_ClearDsv(ID3D11DeviceContext* c, ID3D11DepthStencilView* v, UINT f, FLOAT d, UINT8 st) {
    o_clearDsv(c, qvfr::mvrpass::MapClear(c, v, f, d, st), f, d, st);
}

bool HookContext(ID3D11DeviceContext* c) {
    // ID3D11DeviceContext vtable slots (d3d11.h order).
    return qvfr::ctxhooks::Create(c, 33, (void*)D_OM, (void**)&o_om, "OMSetRenderTargets") &&
           qvfr::ctxhooks::Create(c, 50, (void*)D_ClearRtv, (void**)&o_clearRtv, "ClearRenderTargetView") &&
           qvfr::ctxhooks::Create(c, 53, (void*)D_ClearDsv, (void**)&o_clearDsv, "ClearDepthStencilView") &&
           qvfr::ctxhooks::Create(c, 44, (void*)D_Vp, (void**)&o_vp, "RSSetViewports");
}

void BindG(const Targets& t) {
    ID3D11RenderTargetView* rt[2] = {t.colorRtv.Get(), t.linRtv.Get()};
    g_s.ctx->OMSetRenderTargets(2, rt, t.dsv.Get());
}

// g_bindFirst (the game's order, B8 in the game): nothing is bound before outer's task, the pass binds `t` and then
// clears it. Otherwise (CBeginEye's targets bound before the task) it clears what is bound and then binds `t`.
bool g_bindFirst = false;

MipBiasProbe g_mip;

// The G-buffer part of a pass: clear and bind `t`, VS slots 0-3 (3 cleared), the grid, the refused quad.
bool g_slotVs = false;  // the magenta quad with the VS on MVR's slot (VSSlot3)

void DrawG(const Targets& t, ID3D11Buffer* cam, UINT w, UINT h, bool magenta) {
    ID3D11DeviceContext* c = g_s.ctx;
    if (g_bindFirst) BindG(t);
    ID3D11RenderTargetView* rtv[2] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(2, rtv, &dsv);
    if (rtv[0]) c->ClearRenderTargetView(rtv[0], kClear);
    if (rtv[1]) c->ClearRenderTargetView(rtv[1], kFar);
    if (dsv) c->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
    for (ID3D11RenderTargetView* v : rtv)
        if (v) v->Release();
    if (dsv) dsv->Release();
    if (!g_bindFirst) BindG(t);
    // As the game: a viewport at its full size first, then the target's before the first draw.
    const D3D11_VIEWPORT full{0, 0, (float)kW, (float)kH, 0, 1};
    c->VSSetShader(g_s.vsClip.Get(), nullptr, 0);
    c->RSSetViewports(1, &full);
    D3D11_VIEWPORT vp{0, 0, (float)w, (float)h, 0, 1};
    c->RSSetViewports(1, &vp);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->IASetInputLayout(nullptr);
    c->OMSetDepthStencilState(g_s.ds.Get(), 0);
    c->RSSetState(g_s.rs.Get());
    ID3D11Buffer* cbs[4] = {cam, nullptr, nullptr, nullptr};
    c->VSSetConstantBuffers(0, 4, cbs);
    c->VSSetShader(g_s.vs.Get(), nullptr, 0);
    c->PSSetShader(g_s.ps.Get(), nullptr, 0);
    g_mip.Bind(c, MipBiasProbe::kInside);
    g_mip.Draw(c);
    // The grid: ten quads by one draw, ten by an instanced one and ten by an indexed instanced one.
    c->Draw(10 * 6, 0);
    const UINT stride = 4, offset = 0;
    c->IASetInputLayout(g_s.layout.Get());
    c->IASetVertexBuffers(0, 1, g_s.quadIds.GetAddressOf(), &stride, &offset);
    c->IASetIndexBuffer(g_s.indices.Get(), DXGI_FORMAT_R16_UINT, 0);
    c->VSSetShader(g_s.vsInst.Get(), nullptr, 0);
    c->DrawInstanced(6, 10, 0, 10);
    g_mip.Draw(c);
    c->DrawIndexedInstanced(6, kQuads - 20, 0, 0, 20);
    c->IASetInputLayout(nullptr);
    if (!magenta) return;
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    c->VSSetShader(g_slotVs ? g_s.vsSlot3.Get() : g_s.vsClip.Get(), nullptr, 0);
    c->PSSetShader(g_slotVs ? g_s.ps.Get() : g_s.psMagenta.Get(), nullptr, 0);
    c->Draw(4, 0);
}

// The tail: the mask at 1/4 size from the linear depth (the game's own view of it).
void DrawMask(const Targets& t, UINT w, UINT h) {
    ID3D11DeviceContext* c = g_s.ctx;
    c->OMSetRenderTargets(1, t.maskRtv.GetAddressOf(), nullptr);
    D3D11_VIEWPORT vp{0, 0, (float)w, (float)h, 0, 1};
    c->RSSetViewports(1, &vp);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(g_s.vsFull.Get(), nullptr, 0);
    c->PSSetShader(g_s.psMask.Get(), nullptr, 0);
    c->PSSetShaderResources(0, 1, t.linSrv.GetAddressOf());
    g_mip.Tail(c);
    c->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr;
    c->PSSetShaderResources(0, 1, &none);
}

using TaskFn = void(__fastcall*)(void*);
void* g_vtOuter[32];
void* g_vtBuild[32];
void* g_vtSsao[32];    // B20 K3: CSSAORender, CPhase2Render and CPhase3Render (only their identity: never run)
void* g_vtPhase2[32];
void* g_vtPhase3[32];
struct FakeTask {
    void** vt;
};
FakeTask g_outer{g_vtOuter}, g_build{g_vtBuild};
int g_finish = 0, g_buildRuns = 0, g_focusRuns = 0;

void __fastcall FakeFinish(void*) { ++g_finish; }
// Outer's targets and camera (B20 K2: its clones and its own camera in the corner layout).
const Targets* g_outerT = nullptr;
ID3D11Buffer* g_outerCam = nullptr;
UINT g_outerW = kW, g_outerH = kH;
void __fastcall OuterExecute(void* task) {
    const Targets& t = g_outerT ? *g_outerT : g_s.game;
    DrawG(t, g_outerCam ? g_outerCam : g_s.camOuter.Get(), g_outerW, g_outerH, true);
    DrawMask(t, g_outerW / 4, g_outerH / 4);
    if (g_bindFirst) {  // the game binds its G-buffer again after the masks, draws nothing, unbinds (run 3 of B8)
        BindG(t);
        g_s.ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }
    (*(TaskFn**)task)[0x38 / 8](task);  // the engine's jmp [vtable+0x38]
}
void __fastcall BuildExecute(void* task) {
    ++g_buildRuns;
    (*(TaskFn**)task)[0x38 / 8](task);
}
void __fastcall FocusExecute(void* task) {
    ++g_focusRuns;
    DrawG(g_s.focus, g_s.camFocus.Get(), kFW, kFH, false);
    DrawMask(g_s.focus, kFMW, kFMH);
    (*(TaskFn**)task)[0x38 / 8](task);
}
void RunTask(FakeTask& t) { (*(TaskFn**)&t)[0x48 / 8](&t); }
void Finish(FakeTask& t) { (*(TaskFn**)&t)[0x38 / 8](&t); }

ComPtr<ID3D11Texture2D> Tex(UINT w, UINT h, DXGI_FORMAT f, UINT bind, UINT slices = 1) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = slices;
    d.Format = f;
    d.SampleDesc = {1, 0};
    d.BindFlags = bind;
    if (!bind) {
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    }
    ComPtr<ID3D11Texture2D> t;
    g_s.dev->CreateTexture2D(&d, nullptr, &t);
    return t;
}

bool MakeTargets(Targets& t, UINT w, UINT h) {
    ID3D11Device* dev = g_s.dev;
    t.color = Tex(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    t.lin = Tex(w, h, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    t.depth = Tex(w, h, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL);
    t.mask = Tex(w / 4, h / 4, DXGI_FORMAT_R16_TYPELESS, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    if (!t.color || !t.lin || !t.depth || !t.mask) return false;
    D3D11_RENDER_TARGET_VIEW_DESC rv{};
    rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rv.Format = DXGI_FORMAT_R32_FLOAT;
    D3D11_RENDER_TARGET_VIEW_DESC mv = rv;
    mv.Format = DXGI_FORMAT_R16_FLOAT;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D = {0, 1};
    D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = DXGI_FORMAT_D32_FLOAT;
    dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    return SUCCEEDED(dev->CreateRenderTargetView(t.color.Get(), nullptr, &t.colorRtv)) &&
           SUCCEEDED(dev->CreateRenderTargetView(t.lin.Get(), &rv, &t.linRtv)) &&
           SUCCEEDED(dev->CreateRenderTargetView(t.mask.Get(), &mv, &t.maskRtv)) &&
           SUCCEEDED(dev->CreateShaderResourceView(t.lin.Get(), &sv, &t.linSrv)) &&
           SUCCEEDED(dev->CreateDepthStencilView(t.depth.Get(), &dv, &t.dsv));
}

void Spoil(const Targets& t) {
    ID3D11DeviceContext* c = g_s.ctx;
    c->ClearRenderTargetView(t.colorRtv.Get(), kGarbage);
    c->ClearRenderTargetView(t.linRtv.Get(), kGarbage);
    c->ClearRenderTargetView(t.maskRtv.Get(), kGarbage);
    c->ClearDepthStencilView(t.dsv.Get(), D3D11_CLEAR_DEPTH, 0.25f, 0);
}

// B17: the game's targets as two-slice arrays (the clones module's job in the game), and what the pass asked for.
Targets g_arrT;
std::vector<ID3D11Resource*> g_wanted;
bool IsArrayTarget(ID3D11Resource* r) {
    return r && (r == g_arrT.color.Get() || r == g_arrT.lin.Get() || r == g_arrT.depth.Get());
}
void WantArrayTarget(ID3D11Resource* r, UINT, bool) {
    if (std::find(g_wanted.begin(), g_wanted.end(), r) == g_wanted.end()) g_wanted.push_back(r);
}

// The fake clones module: the focus clone of each game target.
ID3D11Texture2D* CloneOf(ID3D11Resource* r) {
    if (r == g_arrT.color.Get()) return g_s.focus.color.Get();
    if (r == g_arrT.lin.Get()) return g_s.focus.lin.Get();
    if (r == g_arrT.depth.Get()) return g_s.focus.depth.Get();
    if (r == g_s.game.color.Get()) return g_s.focus.color.Get();
    if (r == g_s.game.lin.Get()) return g_s.focus.lin.Get();
    if (r == g_s.game.depth.Get()) return g_s.focus.depth.Get();
    if (r == g_s.game.mask.Get()) return g_s.focus.mask.Get();
    return nullptr;
}
// B20 K2: no focus clones (focus at the game's size), outer's clones behind the game's targets.
Targets g_oc;
ID3D11Texture2D* NoClone(ID3D11Resource*) { return nullptr; }
// S2.2: focus's scene clones (render size) behind the game's targets.
const Targets* g_fsc = nullptr;
ID3D11Texture2D* SceneCloneOf(ID3D11Resource* r) {
    if (!g_fsc) return nullptr;
    if (r == g_s.game.color.Get()) return g_fsc->color.Get();
    if (r == g_s.game.lin.Get()) return g_fsc->lin.Get();
    if (r == g_s.game.depth.Get()) return g_fsc->depth.Get();
    if (r == g_s.game.mask.Get()) return g_fsc->mask.Get();
    return nullptr;
}
ID3D11Resource* OuterOriginal(ID3D11Resource* r) {
    if (r == g_oc.color.Get()) return g_s.game.color.Get();
    if (r == g_oc.lin.Get()) return g_s.game.lin.Get();
    if (r == g_oc.depth.Get()) return g_s.game.depth.Get();
    if (r == g_oc.mask.Get()) return g_s.game.mask.Get();
    return r;
}
// B20 K5b: the game's color and linear depth as three-slice arrays, focus's clones of them their slices (the array itself
// is the clone, slice 1 for eye L, 2 for eye R: as with focus R's twin); the depth and the mask have no focus clone
// (focus at the game's size draws into the game's textures).
const Targets* g_k5 = nullptr;
bool K5bIsArray(ID3D11Resource* r) { return g_k5 && r && (r == g_k5->color.Get() || r == g_k5->lin.Get()); }
ID3D11Texture2D* K5bClone(ID3D11Resource* r) {
    if (!K5bIsArray(r)) return nullptr;
    return r == g_k5->color.Get() ? g_k5->color.Get() : g_k5->lin.Get();
}
int K5bSlice(ID3D11Resource* r, int eye, uint32_t* w, uint32_t* h) {
    if (!K5bIsArray(OuterOriginal(r))) return 0;
    if (w) *w = kW;
    if (h) *h = kH;
    return eye == 1 ? 2 : 1;
}
// B20 K5b with DLSS SR: the game's textures (g_k5e) and focus's fake scene clones of them (g_k5f: single textures in the
// request frame, color and linear depth three-slice arrays of ours after it, g_k5fArrays).
const Targets* g_k5e = nullptr;
const Targets* g_k5f = nullptr;
bool g_k5fArrays = false;
ID3D11Texture2D* K5bSrClone(ID3D11Resource* r) {
    if (!g_k5e || !g_k5f || !r) return nullptr;
    if (r == g_k5e->color.Get()) return g_k5f->color.Get();
    if (r == g_k5e->lin.Get()) return g_k5f->lin.Get();
    if (r == g_k5e->depth.Get()) return g_k5f->depth.Get();
    if (r == g_k5e->mask.Get()) return g_k5f->mask.Get();
    return nullptr;
}
int K5bSrSlice(ID3D11Resource* r, int eye, uint32_t* w, uint32_t* h) {
    if (!g_k5fArrays || !g_k5e || !g_k5f) return 0;
    ID3D11Resource* e = OuterOriginal(r);
    if (e != g_k5e->color.Get() && e != g_k5e->lin.Get()) return 0;
    D3D11_TEXTURE2D_DESC d{};
    g_k5f->color->GetDesc(&d);
    if (w) *w = d.Width;
    if (h) *h = d.Height;
    return eye == 1 ? 2 : 1;
}
std::vector<ID3D11Resource*> g_sceneAsked;
void AskScene(ID3D11Resource* r) { g_sceneAsked.push_back(r); }
bool NoArrays(ID3D11Resource*) { return false; }
std::vector<std::pair<ID3D11Resource*, UINT>> g_asked;
void AskRecord(ID3D11Resource* r, UINT slices, bool) { g_asked.emplace_back(r, slices); }
bool g_jitterOff = false;  // second frame: the engine's offset unknown (view 1 keeps outer's jitter)
bool JitterOf(float out[2]) {
    if (g_jitterOff) return false;
    out[0] = kJitter[0];
    out[1] = kJitter[1];
    return true;
}

// One slice as 32-bit values (RGBA8 or R32F) or 16-bit ones (R16F) widened.
std::vector<uint32_t> Read(ID3D11Texture2D* src, UINT slice = 0) {
    D3D11_TEXTURE2D_DESC d{};
    src->GetDesc(&d);
    ComPtr<ID3D11Texture2D> st = Tex(d.Width, d.Height, d.Format, 0);
    std::vector<uint32_t> px;
    if (!st) return px;
    g_s.ctx->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, src, D3D11CalcSubresource(0, slice, d.MipLevels), nullptr);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(g_s.ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return px;
    const bool half = d.Format == DXGI_FORMAT_R16_TYPELESS;
    px.resize((size_t)d.Width * d.Height);
    for (UINT y = 0; y < d.Height; ++y)
        for (UINT x = 0; x < d.Width; ++x) {
            const uint8_t* row = (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
            uint32_t v = 0;
            memcpy(&v, row + x * (half ? 2 : 4), half ? 2 : 4);
            px[(size_t)y * d.Width + x] = v;
        }
    g_s.ctx->Unmap(st.Get(), 0);
    return px;
}

int ChannelDiff(uint32_t a, uint32_t b) {
    int d = 0;
    for (int s = 0; s < 32; s += 8) d = std::max(d, std::abs((int)((a >> s) & 255) - (int)((b >> s) & 255)));
    return d;
}
float AsFloat(uint32_t v) {
    float f;
    memcpy(&f, &v, 4);
    return f;
}
float Half(uint32_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? m / 1024.0f * std::pow(2.0f, -14.0f) : (1 + m / 1024.0f) * std::pow(2.0f, (float)e - 15);
    return s ? -v : v;
}
uint32_t Pack(const float c[4]) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= (uint32_t)std::lround(c[i] * 255.0f) << (8 * i);
    return v;
}

// D3D11 bilinear sampling with clamp of an R16F image at uv.
float Bilinear(const std::vector<uint32_t>& img, UINT w, UINT h, float u, float v) {
    const float x = u * w - 0.5f, y = v * h - 0.5f;
    const int x0 = (int)std::floor(x), y0 = (int)std::floor(y);
    const float fx = x - x0, fy = y - y0;
    auto at = [&](int xi, int yi) {
        xi = std::clamp(xi, 0, (int)w - 1);
        yi = std::clamp(yi, 0, (int)h - 1);
        return Half(img[(size_t)yi * w + xi]);
    };
    return (at(x0, y0) * (1 - fx) + at(x0 + 1, y0) * fx) * (1 - fy) + (at(x0, y0 + 1) * (1 - fx) + at(x0 + 1, y0 + 1) * fx) * fy;
}

// B20 K2 and S2.2: one frame in the corner layout and what it gave.
struct CornerRun {
    bool made = false, sr = false, same = false, skipBuild = false, skipFocus = false;
    // B20 K3: focus L's early run after outer L's pass, then outer R's pass, then the focus L group.
    bool early = false, earlyL = false, earlyBegan = false, earlyR = true, skipSsao = false, skipPhase2 = false;
    const char* earlyRWhy = nullptr;
    UINT ow = 0, oh = 0, fw = 0, fh = 0, sw = 0, sh = 0;
    qvfr::mvrpass::TestState st{}, st2{};
    std::vector<uint32_t> refC, refL, refD, refM, refFC, refFL, refFD, c, l, d, m, fc, fl, fd, fm;
};

}  // namespace

int RunMvrPass() {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    bool debugLayer = false;
    if (!OpenSmokeDevice(dev, ctx, debugLayer)) return 1;
    ComPtr<ID3D11InfoQueue> info;
    if (debugLayer) dev.As(&info);
    if (!qvfr::mvrvs::TestInstall(dev.Get())) {
        printf("MVR pass: the VS hook could not be installed: SKIPPED\n");
        return 0;
    }
    if (qvfr::mvrvs::DeviceApi(dev.Get()) != SmokeApi()) {
        printf("MVR pass: %s\n", g_smokeInstancing ? "FAIL (the graphics card did not get the instanced patch)"
                                              : "no NVIDIA Multi-View Rendering on this GPU: SKIPPED");
        return g_smokeInstancing ? 1 : 0;
    }
    // By instancing the plain draws get their second view in the sun effects module's hooks.
    if (g_smokeInstancing && !qvfr::sunfx::TestInstall(dev.Get(), ctx.Get())) {
        printf("MVR pass: FAIL (the draw hooks could not be installed)\n");
        return 1;
    }
    g_s.dev = dev.Get();
    g_s.ctx = ctx.Get();

    ComPtr<ID3DBlob> vsCode = Compile("VS", "vs_5_0"), clipCode = Compile("VSClip", "vs_5_0"),
                     fullCode = Compile("VSFull", "vs_5_0"), psCode = Compile("PS", "ps_5_0"),
                     magCode = Compile("PSMagenta", "ps_5_0"), maskCode = Compile("PSMask", "ps_5_0"),
                     slot3Code = Compile("VSSlot3", "vs_5_0"), instCode = Compile("VSInst", "vs_5_0");
    if (!vsCode || !clipCode || !fullCode || !psCode || !magCode || !maskCode || !slot3Code || !instCode) return 1;
    qvfr::mvrvs::TestSetEnabled(true);
    auto vsMake = [&](ID3DBlob* b, ComPtr<ID3D11VertexShader>& out) {
        return SUCCEEDED(dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &out));
    };
    auto psMake = [&](ID3DBlob* b, ComPtr<ID3D11PixelShader>& out) {
        return SUCCEEDED(dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &out));
    };
    bool made = vsMake(vsCode.Get(), g_s.vs) && vsMake(clipCode.Get(), g_s.vsClip) && vsMake(fullCode.Get(), g_s.vsFull) &&
                psMake(psCode.Get(), g_s.ps) && psMake(magCode.Get(), g_s.psMagenta) && psMake(maskCode.Get(), g_s.psMask) &&
                vsMake(slot3Code.Get(), g_s.vsSlot3) && vsMake(instCode.Get(), g_s.vsInst);
    {
        const D3D11_INPUT_ELEMENT_DESC el{"QUAD", 0, DXGI_FORMAT_R32_UINT, 0, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1};
        UINT ids[kQuads];
        for (UINT i = 0; i < kQuads; ++i) ids[i] = i;
        const uint16_t idx[6] = {0, 1, 2, 3, 4, 5};
        const D3D11_BUFFER_DESC vb{sizeof(ids), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
        const D3D11_BUFFER_DESC ib{sizeof(idx), D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA vd{ids, 0, 0}, id{idx, 0, 0};
        made = made &&
               SUCCEEDED(dev->CreateInputLayout(&el, 1, instCode->GetBufferPointer(), instCode->GetBufferSize(),
                                                &g_s.layout)) &&
               SUCCEEDED(dev->CreateBuffer(&vb, &vd, &g_s.quadIds)) && SUCCEEDED(dev->CreateBuffer(&ib, &id, &g_s.indices));
    }
    const bool slotMarked = !qvfr::mvrvs::IsPatched(g_s.vsSlot3.Get()) && qvfr::mvrvs::SlotClash(g_s.vsSlot3.Get()) &&
                            !qvfr::mvrvs::SlotClash(g_s.vsClip.Get()) && !qvfr::mvrvs::SlotClash(g_s.vs.Get()) &&
                            qvfr::mvrvs::TestGet().slotClash == 1;
    const bool vsPatched = qvfr::mvrvs::IsPatched(g_s.vs.Get()) && qvfr::mvrvs::IsPatched(g_s.vsInst.Get()) && !qvfr::mvrvs::IsPatched(g_s.vsClip.Get()) &&
                           qvfr::mvrvs::IsPatched(g_s.vsFull.Get());

    const double sx = 2 / (kX1 - kX0), ox = -(kX1 + kX0) / (kX1 - kX0);
    const double sy = 2 / (kY1 - kY0), oy = -(kY1 + kY0) / (kY1 - kY0);
    float po[16], pf[16];
    OuterProj(po);
    FocusProj(po, sx, ox, sy, oy, pf);
    Jitter(po, kJitter[0] / kW, kJitter[1] / kH);
    Jitter(pf, kJitter[0] / kFW, kJitter[1] / kFH);
    auto cbuf = [&](const float* m, ComPtr<ID3D11Buffer>& b) {
        D3D11_BUFFER_DESC bd{64, D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA init{m, 0, 0};
        return SUCCEEDED(dev->CreateBuffer(&bd, &init, &b));
    };
    ComPtr<ID3D11Buffer> game3;  // the game's buffer in VS slot 3 before the pass
    const float zeros[64] = {};
    D3D11_BUFFER_DESC bd3{256, D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA init3{zeros, 0, 0};
    made = made && cbuf(po, g_s.camOuter) && cbuf(pf, g_s.camFocus) &&
           SUCCEEDED(dev->CreateBuffer(&bd3, &init3, &game3)) && MakeTargets(g_s.game, kW, kH) &&
           MakeTargets(g_s.focus, kFW, kFH);
    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable = TRUE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsd.DepthFunc = D3D11_COMPARISON_LESS;
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    made = made && SUCCEEDED(dev->CreateDepthStencilState(&dsd, &g_s.ds)) &&
           SUCCEEDED(dev->CreateRasterizerState(&rd, &g_s.rs));
    if (!made) {
        printf("MVR pass: D3D11 objects could not be made\n");
        return 1;
    }
    for (void*& p : g_vtOuter) p = (void*)&FakeFinish;
    for (void*& p : g_vtBuild) p = (void*)&FakeFinish;
    g_vtOuter[0x48 / 8] = (void*)&OuterExecute;
    g_vtBuild[0x48 / 8] = (void*)&BuildExecute;

    // References without the module: outer's pass and focus's own (the hooks are not in yet).
    BindG(g_s.game);
    DrawG(g_s.game, g_s.camOuter.Get(), kW, kH, true);
    DrawMask(g_s.game, kMW, kMH);
    const std::vector<uint32_t> refC = Read(g_s.game.color.Get()), refL = Read(g_s.game.lin.Get()),
                                refD = Read(g_s.game.depth.Get()), refM = Read(g_s.game.mask.Get());
    BindG(g_s.focus);
    DrawG(g_s.focus, g_s.camFocus.Get(), kFW, kFH, false);
    DrawMask(g_s.focus, kFMW, kFMH);
    const std::vector<uint32_t> refFC = Read(g_s.focus.color.Get()), refFL = Read(g_s.focus.lin.Get()),
                                refFD = Read(g_s.focus.depth.Get()), refFM = Read(g_s.focus.mask.Get());
    Spoil(g_s.game);
    Spoil(g_s.focus);

    if (!HookContext(ctx.Get())) {
        printf("MVR pass: context hooks could not be installed\n");
        return 1;
    }
    // The G-buffer pass alone, without the live forward (mvr_gbuffer_with_forward would keep focus's own pass).
    qvfr::mvrpass::TestSetGbufferWithForward(false);
    qvfr::mvrpass::TestSetup(ctx.Get(), g_vtOuter, g_vtBuild, &CloneOf, &JitterOf);
    if (!SmokeProtect(ctx.Get())) return 1;
    qvfr::mvrpass::TestNative(&IsArrayTarget, &WantArrayTarget);
    qvfr::mvrpass::TestDepthBias(0, 0.0f, false);  // the depth as MVR draws it; the depth fix has its own frames
    // Outer L's group: CBeginEye's targets and window, then the pass.
    qvfr::mvrpass::OnFrameStart(true);
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    ctx->VSSetConstantBuffers(qvfr::mvrvs::kCbSlot, 1, game3.GetAddressOf());
    BindG(g_s.game);
    const bool outerSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&g_outer, 0);
    if (!outerSkip) RunTask(g_outer);
    qvfr::mvrpass::AfterTask((uint8_t*)&g_outer);
    ComPtr<ID3D11Buffer> slot3;
    ctx->VSGetConstantBuffers(qvfr::mvrvs::kCbSlot, 1, &slot3);
    const qvfr::mvrpass::TestState st = qvfr::mvrpass::TestGet();
    const std::vector<uint32_t> gC = Read(g_s.game.color.Get()), gL = Read(g_s.game.lin.Get()),
                                gD = Read(g_s.game.depth.Get()), gM = Read(g_s.game.mask.Get());
    std::vector<uint32_t> s1;
    if (ID3D11Texture2D* arr = qvfr::mvrpass::TestArray(0)) s1 = Read(arr, 1);

    // Focus L's group: its build task and its CPhase1Render (the outer's vtable: the module knows the task by it).
    qvfr::mvrpass::FocusGroup(0, true);
    BindG(g_s.focus);
    const int finishBefore = g_finish;
    const bool buildSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&g_build, 2);
    if (buildSkip)
        Finish(g_build);
    else
        RunTask(g_build);
    FakeTask focusAsPhase1{g_vtOuter};  // a CPhase1Render of the focus group: same class, other object
    void* focusVt[32];
    memcpy(focusVt, g_vtOuter, sizeof(focusVt));
    focusVt[0x48 / 8] = (void*)&FocusExecute;
    const bool focusSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&focusAsPhase1, 2);
    if (focusSkip) {
        Finish(focusAsPhase1);
    } else {
        focusAsPhase1.vt = focusVt;  // the engine's own run of focus's pass
        RunTask(focusAsPhase1);
    }
    const int focusFinish = g_finish - finishBefore;
    const qvfr::mvrpass::TestState st2 = qvfr::mvrpass::TestGet();
    const bool sunMasks = qvfr::mvrpass::SunMasksFromOuter(0) && !qvfr::mvrpass::SunMasksFromOuter(1);  // L filled
    const int buildRuns1 = g_buildRuns, focusRuns1 = g_focusRuns;  // the first frame's (later frames add to them)
    const std::vector<uint32_t> fC = Read(g_s.focus.color.Get()), fL = Read(g_s.focus.lin.Get()),
                                fD = Read(g_s.focus.depth.Get()), fM = Read(g_s.focus.mask.Get());
    qvfr::mvrpass::TestEnd();
    // MVR's slots: a frame whose outer pass draws with the VS on VS constant buffer 3; MVR off from the next frame.
    const bool slotOffBefore = qvfr::mvrpass::TestSlotOff();
    g_slotVs = true;
    qvfr::mvrpass::OnFrameStart(true);
    const bool sunMasksOver = !qvfr::mvrpass::SunMasksFromOuter(0);  // only in the frame of the fill
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    BindG(g_s.game);
    if (!qvfr::mvrpass::BeforeTask((uint8_t*)&g_outer, 0)) RunTask(g_outer);
    qvfr::mvrpass::AfterTask((uint8_t*)&g_outer);
    const unsigned slotPasses = qvfr::mvrpass::TestGet().passes;
    const uint64_t slotDraws = qvfr::mvrpass::TestSlotDraws();
    qvfr::mvrpass::TestEnd();
    g_slotVs = false;
    qvfr::mvrpass::OnFrameStart(true);
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    BindG(g_s.game);
    if (!qvfr::mvrpass::BeforeTask((uint8_t*)&g_outer, 0)) RunTask(g_outer);
    qvfr::mvrpass::AfterTask((uint8_t*)&g_outer);
    const unsigned slotOffPasses = qvfr::mvrpass::TestGet().passes;
    const bool slotOff = qvfr::mvrpass::TestSlotOff();
    qvfr::mvrpass::TestEnd();
    qvfr::mvrpass::TestSlotReset();
    const bool slotOk = slotMarked && !slotOffBefore && slotPasses == 1 && slotDraws >= 1 && slotOff &&
                        slotOffPasses == 0;
    // Negative check, next frame: without the engine's offset view 1 keeps outer's jitter (gate B7) and focus differs.
    g_jitterOff = true;
    qvfr::mvrpass::OnFrameStart(true);
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    BindG(g_s.game);
    if (!qvfr::mvrpass::BeforeTask((uint8_t*)&g_outer, 0)) RunTask(g_outer);
    qvfr::mvrpass::AfterTask((uint8_t*)&g_outer);
    const bool noJitter = !qvfr::mvrpass::TestGet().jitterKnown;
    qvfr::mvrpass::FocusGroup(0, true);
    BindG(g_s.focus);
    FakeTask focusAgain{g_vtOuter};
    if (qvfr::mvrpass::BeforeTask((uint8_t*)&g_build, 2)) Finish(g_build);
    if (qvfr::mvrpass::BeforeTask((uint8_t*)&focusAgain, 2)) Finish(focusAgain);
    const std::vector<uint32_t> nC = Read(g_s.focus.color.Get());
    qvfr::mvrpass::TestEnd();
    // The game's order (third frame): no target bound at outer's task, the MVR part starts at its first bind.
    g_jitterOff = false;
    g_bindFirst = true;
    Spoil(g_s.game);
    Spoil(g_s.focus);
    qvfr::mvrpass::OnFrameStart(true);
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    const bool lateOuterSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&g_outer, 0);
    if (!lateOuterSkip) RunTask(g_outer);
    qvfr::mvrpass::AfterTask((uint8_t*)&g_outer);
    const qvfr::mvrpass::TestState st3 = qvfr::mvrpass::TestGet();
    const std::vector<uint32_t> lC = Read(g_s.game.color.Get()), lD = Read(g_s.game.depth.Get());
    qvfr::mvrpass::FocusGroup(0, true);
    BindG(g_s.focus);
    const int lateFinishBefore = g_finish, lateRunsBefore = g_buildRuns + g_focusRuns;
    FakeTask focusLate{g_vtOuter};
    if (qvfr::mvrpass::BeforeTask((uint8_t*)&g_build, 2)) Finish(g_build);
    if (qvfr::mvrpass::BeforeTask((uint8_t*)&focusLate, 2)) Finish(focusLate);
    const int lateFinish = g_finish - lateFinishBefore, lateRuns = g_buildRuns + g_focusRuns - lateRunsBefore;
    const std::vector<uint32_t> lfC = Read(g_s.focus.color.Get()), lfD = Read(g_s.focus.depth.Get());
    const qvfr::mvrpass::TestState st4 = qvfr::mvrpass::TestGet();
    qvfr::mvrpass::TestEnd();
    // Overwrite mode (fourth frame): focus runs its own tasks, its clones get the stash after its CPhase1Render.
    qvfr::mvrpass::SetMode(qvfr::mvrpass::Mode::Overwrite);
    qvfr::mvrpass::OnFrameStart(true);
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    if (!qvfr::mvrpass::BeforeTask((uint8_t*)&g_outer, 0)) RunTask(g_outer);
    qvfr::mvrpass::AfterTask((uint8_t*)&g_outer);
    qvfr::mvrpass::FocusGroup(0, true);
    BindG(g_s.focus);
    const int owBuild = g_buildRuns, owFocus = g_focusRuns;
    FakeTask focusOw{g_vtOuter};
    const bool owSkipBuild = qvfr::mvrpass::BeforeTask((uint8_t*)&g_build, 2);
    if (!owSkipBuild) RunTask(g_build);
    const bool owSkipFocus = qvfr::mvrpass::BeforeTask((uint8_t*)&focusOw, 2);
    if (!owSkipFocus) {
        focusOw.vt = focusVt;
        RunTask(focusOw);
        qvfr::mvrpass::AfterTask((uint8_t*)&focusOw);
    }
    const qvfr::mvrpass::TestState st5 = qvfr::mvrpass::TestGet();
    const std::vector<uint32_t> owC = Read(g_s.focus.color.Get());
    qvfr::mvrpass::TestEnd();
    // Depth bias (fifth frame, the game's order): focus's depth from outer moved 32 steps farther, nothing else.
    qvfr::mvrpass::SetMode(qvfr::mvrpass::Mode::Skip);
    qvfr::mvrpass::TestDepthBias(32, 0.0f, false);
    qvfr::mvrpass::OnFrameStart(true);
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    if (!qvfr::mvrpass::BeforeTask((uint8_t*)&g_outer, 0)) RunTask(g_outer);
    qvfr::mvrpass::AfterTask((uint8_t*)&g_outer);
    qvfr::mvrpass::FocusGroup(0, true);
    BindG(g_s.focus);
    FakeTask focusBias{g_vtOuter};
    const bool biasSkipBuild = qvfr::mvrpass::BeforeTask((uint8_t*)&g_build, 2);
    if (biasSkipBuild) Finish(g_build);
    const bool biasSkipFocus = qvfr::mvrpass::BeforeTask((uint8_t*)&focusBias, 2);
    if (biasSkipFocus) Finish(focusBias);
    const std::vector<uint32_t> bD = Read(g_s.focus.depth.Get());
    qvfr::mvrpass::TestEnd();
    // Slope only (sixth frame): 1 pixel's worth of the local slope, no constant steps.
    qvfr::mvrpass::TestDepthBias(0, 1.0f, false);
    qvfr::mvrpass::OnFrameStart(true);
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    if (!qvfr::mvrpass::BeforeTask((uint8_t*)&g_outer, 0)) RunTask(g_outer);
    qvfr::mvrpass::AfterTask((uint8_t*)&g_outer);
    qvfr::mvrpass::FocusGroup(0, true);
    BindG(g_s.focus);
    FakeTask focusSlope{g_vtOuter};
    if (qvfr::mvrpass::BeforeTask((uint8_t*)&g_build, 2)) Finish(g_build);
    if (qvfr::mvrpass::BeforeTask((uint8_t*)&focusSlope, 2)) Finish(focusSlope);
    const std::vector<uint32_t> slD = Read(g_s.focus.depth.Get());
    qvfr::mvrpass::TestEnd();
    // Dilation (seventh frame): the farthest of 3 x 3 plus 32 steps (the settings' defaults for the fix).
    qvfr::mvrpass::TestDepthBias(32, 0.0f, true);
    qvfr::mvrpass::OnFrameStart(true);
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    if (!qvfr::mvrpass::BeforeTask((uint8_t*)&g_outer, 0)) RunTask(g_outer);
    qvfr::mvrpass::AfterTask((uint8_t*)&g_outer);
    qvfr::mvrpass::FocusGroup(0, true);
    BindG(g_s.focus);
    FakeTask focusDilate{g_vtOuter};
    if (qvfr::mvrpass::BeforeTask((uint8_t*)&g_build, 2)) Finish(g_build);
    if (qvfr::mvrpass::BeforeTask((uint8_t*)&focusDilate, 2)) Finish(focusDilate);
    const std::vector<uint32_t> dlD = Read(g_s.focus.depth.Get());
    qvfr::mvrpass::TestEnd();
    qvfr::mvrpass::TestDepthBias(0, 0.0f, false);
    qvfr::mvrpass::SetMode(qvfr::mvrpass::Mode::Skip);
    g_bindFirst = false;
    // B15 (eighth frame, as the first): the corners through the stash (mvr_direct_extract off) give the same clones bit
    // for bit as straight into them (the first frame).
    qvfr::mvrpass::SetDirectExtract(false);
    Spoil(g_s.focus);
    qvfr::mvrpass::OnFrameStart(true);
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    ctx->VSSetConstantBuffers(qvfr::mvrvs::kCbSlot, 1, game3.GetAddressOf());
    BindG(g_s.game);
    if (!qvfr::mvrpass::BeforeTask((uint8_t*)&g_outer, 0)) RunTask(g_outer);
    qvfr::mvrpass::AfterTask((uint8_t*)&g_outer);
    const qvfr::mvrpass::TestState st8 = qvfr::mvrpass::TestGet();
    qvfr::mvrpass::FocusGroup(0, true);
    BindG(g_s.focus);
    FakeTask focusStash{g_vtOuter};
    if (qvfr::mvrpass::BeforeTask((uint8_t*)&g_build, 2)) Finish(g_build);
    const bool stashSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&focusStash, 2);
    if (stashSkip) Finish(focusStash);
    const qvfr::mvrpass::TestState st9 = qvfr::mvrpass::TestGet();
    const std::vector<uint32_t> sC = Read(g_s.focus.color.Get()), sL = Read(g_s.focus.lin.Get()),
                                sD = Read(g_s.focus.depth.Get()), sM = Read(g_s.focus.mask.Get());
    qvfr::mvrpass::TestEnd();
    qvfr::mvrpass::SetDirectExtract(true);
    // B17 (ninth frame, as the first): the game's outer-size targets are two-slice arrays with TEXTURE2D views (slice
    // 0), as the clones module makes them: no copy in or back, outer's slice 0 and focus's clones as in the first frame.
    // Tenth frame: mvr_native_targets off, the same arrays through copies again.
    const std::vector<ID3D11Resource*> wanted = g_wanted;
    bool arraysMade = false;
    {
        Targets& a = g_arrT;
        a.color = Tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 2);
        a.lin = Tex(kW, kH, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 2);
        a.depth = Tex(kW, kH, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, 2);
        a.mask = g_s.game.mask;
        a.maskRtv = g_s.game.maskRtv;
        D3D11_RENDER_TARGET_VIEW_DESC cv{};
        cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        cv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        D3D11_RENDER_TARGET_VIEW_DESC lv = cv;
        lv.Format = DXGI_FORMAT_R32_FLOAT;
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_FLOAT;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D = {0, 1};
        D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT;
        dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        arraysMade = a.color && a.lin && a.depth &&
                     SUCCEEDED(dev->CreateRenderTargetView(a.color.Get(), &cv, &a.colorRtv)) &&
                     SUCCEEDED(dev->CreateRenderTargetView(a.lin.Get(), &lv, &a.linRtv)) &&
                     SUCCEEDED(dev->CreateShaderResourceView(a.lin.Get(), &sv, &a.linSrv)) &&
                     SUCCEEDED(dev->CreateDepthStencilView(a.depth.Get(), &dv, &a.dsv));
    }
    const Targets plainGame = g_s.game;
    qvfr::mvrpass::TestState stN[2], stNF[2];
    std::vector<uint32_t> nGC[2], nGL[2], nGD[2], nGM[2], nFC[2], nFL[2], nFD[2], nFM[2];
    bool nSkip[2] = {};
    if (arraysMade) {
        g_s.game = g_arrT;
        for (int m = 0; m < 2; ++m) {
            qvfr::mvrpass::SetNativeTargets(m == 0);
            Spoil(g_s.game);
            Spoil(g_s.focus);
            qvfr::mvrpass::OnFrameStart(true);
            qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
            ctx->VSSetConstantBuffers(qvfr::mvrvs::kCbSlot, 1, game3.GetAddressOf());
            BindG(g_s.game);
            if (!qvfr::mvrpass::BeforeTask((uint8_t*)&g_outer, 0)) RunTask(g_outer);
            qvfr::mvrpass::AfterTask((uint8_t*)&g_outer);
            stN[m] = qvfr::mvrpass::TestGet();
            nGC[m] = Read(g_s.game.color.Get());
            nGL[m] = Read(g_s.game.lin.Get());
            nGD[m] = Read(g_s.game.depth.Get());
            nGM[m] = Read(g_s.game.mask.Get());
            qvfr::mvrpass::FocusGroup(0, true);
            BindG(g_s.focus);
            FakeTask focusNative{g_vtOuter};
            if (qvfr::mvrpass::BeforeTask((uint8_t*)&g_build, 2)) Finish(g_build);
            nSkip[m] = qvfr::mvrpass::BeforeTask((uint8_t*)&focusNative, 2);
            if (nSkip[m]) Finish(focusNative);
            stNF[m] = qvfr::mvrpass::TestGet();
            nFC[m] = Read(g_s.focus.color.Get());
            nFL[m] = Read(g_s.focus.lin.Get());
            nFD[m] = Read(g_s.focus.depth.Get());
            nFM[m] = Read(g_s.focus.mask.Get());
            qvfr::mvrpass::TestEnd();
        }
        qvfr::mvrpass::SetNativeTargets(true);
        g_s.game = plainGame;
    }
    // B20 K2 (last frames): the corner layout. References first, without a pass (the module does nothing then).
    // Outer draws into its clones (ow x oh); focus's targets are the game's (K2: focus at the game's size, no clones) or,
    // with DLSS SR (S2.2), fake scene clones at fw x fh. The game is kW x kH, the views outer kW x kH and focus kFW x kFH
    // with SR.
    // B20 K3 (`early`): focus L's early run right after outer L's pass (the stash goes into focus's targets now), then
    // outer R's pass (its focus R into the stash only: it must not touch focus L's targets), focus R's early run
    // refused, and the focus L group skips its G-buffer pass, SSAO and lights without a second fill.
    // `same`: outer, focus and the game at one size (no corner layout): outer draws into the game's targets, focus's are
    // fake clones of that size.
    auto corner = [&](UINT ow, UINT oh, UINT fw, UINT fh, bool sr, bool early = false, bool same = false) {
        CornerRun r;
        r.early = early;
        r.same = same;
        r.ow = ow;
        r.oh = oh;
        r.fw = fw;
        r.fh = fh;
        r.sw = std::max(ow, fw);
        r.sh = std::max(oh, fh);
        r.sr = sr;
        Targets oc, fsc;
        if (same) oc = g_s.game;
        bool made = (same || MakeTargets(oc, ow, oh)) && (!(sr || same) || MakeTargets(fsc, fw, fh));
        ComPtr<ID3D11Buffer> camO, camF;
        float ko[16], kf[16];
        OuterProj(ko);
        FocusProj(ko, sx, ox, sy, oy, kf);
        Jitter(ko, kJitter[0] / ow, kJitter[1] / oh);
        Jitter(kf, kJitter[0] / fw, kJitter[1] / fh);
        made = made && cbuf(ko, camO) && cbuf(kf, camF);
        if (!made) return r;
        r.made = true;
        const Targets& ft = sr || same ? fsc : g_s.game;
        BindG(oc);
        DrawG(oc, camO.Get(), ow, oh, true);
        DrawMask(oc, ow / 4, oh / 4);
        r.refC = Read(oc.color.Get());
        r.refL = Read(oc.lin.Get());
        r.refD = Read(oc.depth.Get());
        r.refM = Read(oc.mask.Get());
        BindG(ft);
        DrawG(ft, camF.Get(), fw, fh, false);
        r.refFC = Read(ft.color.Get());
        r.refFL = Read(ft.lin.Get());
        r.refFD = Read(ft.depth.Get());
        Spoil(oc);
        Spoil(ft);
        g_oc = oc;
        g_fsc = sr || same ? &fsc : nullptr;
        qvfr::mvrpass::TestSetup(ctx.Get(), g_vtOuter, g_vtBuild, g_fsc ? &SceneCloneOf : &NoClone, &JitterOf);
        qvfr::mvrpass::TestOriginal(&OuterOriginal);
        if (sr) {
            qvfr::mvrpass::SetSizes(kW, kH, kW, kH, kFW, kFH);
            qvfr::mvrpass::SetSceneSizes(ow, oh, fw, fh);
            qvfr::mvrpass::SetSrActive(true);
        } else {
            qvfr::mvrpass::SetSizes(kW, kH, ow, oh, kW, kH);
        }
        g_outerT = &oc;
        g_outerCam = camO.Get();
        g_outerW = ow;
        g_outerH = oh;
        qvfr::mvrpass::OnFrameStart(true);
        qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
        ctx->VSSetConstantBuffers(qvfr::mvrvs::kCbSlot, 1, game3.GetAddressOf());
        BindG(oc);
        if (!qvfr::mvrpass::BeforeTask((uint8_t*)&g_outer, 0)) RunTask(g_outer);
        qvfr::mvrpass::AfterTask((uint8_t*)&g_outer);
        r.st = qvfr::mvrpass::TestGet();
        r.c = Read(oc.color.Get());
        r.l = Read(oc.lin.Get());
        r.d = Read(oc.depth.Get());
        r.m = Read(oc.mask.Get());
        if (early) {
            qvfr::mvrpass::TestEarly(g_vtSsao, g_vtPhase2, g_vtPhase3);
            r.earlyL = qvfr::mvrpass::EarlyWanted(0);
            r.earlyBegan = r.earlyL && qvfr::mvrpass::EarlyBegin(0, true);
            if (r.earlyBegan) qvfr::mvrpass::EarlyEnd(0, 0, true);
            // Outer R's pass (outer's clones were read above), with the forward setting on for focus R's question.
            qvfr::mvrpass::SetWindow(1, true, sx, ox, sy, oy, kW, kH);
            BindG(oc);
            if (!qvfr::mvrpass::BeforeTask((uint8_t*)&g_outer, 1)) RunTask(g_outer);
            qvfr::mvrpass::AfterTask((uint8_t*)&g_outer);
            qvfr::mvrpass::SetForward(true);
            r.earlyR = qvfr::mvrpass::EarlyWanted(1);
            r.earlyRWhy = qvfr::mvrpass::TestGet().earlyWhy;
            qvfr::mvrpass::SetForward(false);
        } else {
            qvfr::mvrpass::FocusGroup(0, true);
        }
        BindG(ft);
        FakeTask focusCorner{g_vtOuter};
        r.skipBuild = qvfr::mvrpass::BeforeTask((uint8_t*)&g_build, 2);
        if (r.skipBuild) Finish(g_build);
        r.skipFocus = qvfr::mvrpass::BeforeTask((uint8_t*)&focusCorner, 2);
        if (r.skipFocus) Finish(focusCorner);
        if (early) {
            FakeTask ssao{g_vtSsao}, phase2{g_vtPhase2};
            r.skipSsao = qvfr::mvrpass::BeforeTask((uint8_t*)&ssao, 2);
            r.skipPhase2 = qvfr::mvrpass::BeforeTask((uint8_t*)&phase2, 2);
            qvfr::mvrpass::TestEarly(nullptr, nullptr, nullptr);
        }
        r.st2 = qvfr::mvrpass::TestGet();
        r.fc = Read(ft.color.Get());
        r.fl = Read(ft.lin.Get());
        r.fd = Read(ft.depth.Get());
        r.fm = Read(ft.mask.Get());
        qvfr::mvrpass::TestEnd();
        g_outerT = nullptr;
        g_outerCam = nullptr;
        g_outerW = kW;
        g_outerH = kH;
        qvfr::mvrpass::SetSrActive(false);
        qvfr::mvrpass::SetSceneSizes(0, 0, 0, 0);
        qvfr::mvrpass::SetSizes(0, 0, 0, 0, 0, 0);
        qvfr::mvrpass::TestOriginal(nullptr);
        g_fsc = nullptr;
        g_oc = Targets{};
        return r;
    };
    const CornerRun kRuns[] = {
        corner(kOW, kOH, kW, kH, false),  // B20 K2: outer 56 x 40, focus at the game's size
        corner(40, 32, 56, 48, true),     // S2.2: R_o < R_f, slices 56 x 48
        corner(64, 56, 48, 40, true),     // S2.2: R_o >= R_f, slices outer's own 64 x 56
        corner(64, 32, 48, 48, true),     // S2.2: mixed, slices 64 x 48
        corner(kOW, kOH, kW, kH, false, true),  // B20 K3: focus L's early run into the game's targets
        corner(40, 32, 56, 48, true, true),     // B20 K3: ... into focus's scene clones (DLSS SR)
        corner(64, 32, 48, 48, true, true),     // B20 K3: ... mixed sizes
        corner(kW, kH, kW, kH, false, false, true),  // all at the game's size
        corner(kW, kH, kW, kH, false, true, true),   // ... with focus L's early run
    };
    // B20 K5b: outer 56 x 40 in the corner layout, focus at the game's size; focus R's window moved to the right.
    struct K5bRun {
        bool made = false, asked = false, skip[2] = {};
        UINT ow = 0, oh = 0, fw = 0, fh = 0;
        qvfr::mvrpass::TestState st[2]{}, stF[2]{};
        std::vector<uint32_t> refO[4], refF[2][3], o[2][4], slice1L[2], slice1[2], slice2[2], d[2];
    };
    // B20 K5b with DLSS SR (`sr`): outer's scene 40 x 32, focus's 56 x 48 (the game kW x kH): focus's targets are fake
    // scene clones; the request frame asks for the color's and linear depth's as three-slice arrays (WantSceneSlices),
    // the next frame has them as arrays of their own (not the game's textures), focus L slice 1, focus R slice 2.
    auto runK5b = [&](bool sr) {
        K5bRun k5;
        const UINT ow = sr ? 40 : kOW, oh = sr ? 32 : kOH, fw = sr ? 56 : kW, fh = sr ? 48 : kH;
        k5.ow = ow;
        k5.oh = oh;
        k5.fw = fw;
        k5.fh = fh;
        const double ox2 = ox + 0.2;
        Targets oc, eng1, a3, ref, fs1;
        bool ok5 = MakeTargets(oc, ow, oh) && MakeTargets(eng1, kW, kH) && MakeTargets(ref, fw, fh) &&
                   (!sr || MakeTargets(fs1, fw, fh));
        a3.color = Tex(fw, fh, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 3);
        a3.lin = Tex(fw, fh, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 3);
        // no focus clone of the depth and the mask: the game's own textures (with SR focus's scene clones)
        a3.depth = sr ? fs1.depth : eng1.depth;
        a3.mask = sr ? fs1.mask : eng1.mask;
        ComPtr<ID3D11Buffer> camO, camF[2];
        float ko[16], kf[2][16];
        OuterProj(ko);
        FocusProj(ko, sx, ox, sy, oy, kf[0]);
        FocusProj(ko, sx, ox2, sy, oy, kf[1]);
        Jitter(ko, kJitter[0] / ow, kJitter[1] / oh);
        for (float* f : kf) Jitter(f, kJitter[0] / fw, kJitter[1] / fh);
        ok5 = ok5 && a3.color && a3.lin && cbuf(ko, camO) && cbuf(kf[0], camF[0]) && cbuf(kf[1], camF[1]);
        if (ok5) {
            k5.made = true;
            BindG(oc);
            DrawG(oc, camO.Get(), ow, oh, true);
            DrawMask(oc, ow / 4, oh / 4);
            k5.refO[0] = Read(oc.color.Get());
            k5.refO[1] = Read(oc.lin.Get());
            k5.refO[2] = Read(oc.depth.Get());
            k5.refO[3] = Read(oc.mask.Get());
            for (int e = 0; e < 2; ++e) {
                BindG(ref);
                DrawG(ref, camF[e].Get(), fw, fh, false);
                k5.refF[e][0] = Read(ref.color.Get());
                k5.refF[e][1] = Read(ref.lin.Get());
                k5.refF[e][2] = Read(ref.depth.Get());
            }
            const Targets keep = g_s.game;
            g_oc = oc;
            g_outerT = &oc;
            g_outerCam = camO.Get();
            g_outerW = ow;
            g_outerH = oh;
            qvfr::mvrpass::TestOriginal(&OuterOriginal);
            if (sr) {
                qvfr::mvrpass::SetSizes(kW, kH, kW, kH, kFW, kFH);
                qvfr::mvrpass::SetSceneSizes(ow, oh, fw, fh);
                qvfr::mvrpass::SetSrActive(true);
            } else {
                qvfr::mvrpass::SetSizes(kW, kH, kOW, kOH, kW, kH);
            }
            auto outerPass = [&](int e) {
                FakeTask outerE{g_vtOuter};
                ctx->VSSetConstantBuffers(qvfr::mvrvs::kCbSlot, 1, game3.GetAddressOf());
                BindG(oc);
                if (!qvfr::mvrpass::BeforeTask((uint8_t*)&outerE, e)) RunTask(outerE);
                qvfr::mvrpass::AfterTask((uint8_t*)&outerE);
            };
            // Frame 1: the game's single textures; the pass asks for the arrays.
            g_s.game = eng1;
            g_asked.clear();
            g_sceneAsked.clear();
            g_k5e = sr ? &eng1 : nullptr;
            g_k5f = sr ? &fs1 : nullptr;
            g_k5fArrays = false;
            qvfr::mvrpass::TestSetup(ctx.Get(), g_vtOuter, g_vtBuild, sr ? &K5bSrClone : &NoClone, &JitterOf);
            qvfr::mvrpass::TestNative(&NoArrays, &AskRecord);
            qvfr::mvrpass::TestSceneSlices(&AskScene);
            Spoil(oc);
            qvfr::mvrpass::OnFrameStart(true);
            qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
            outerPass(0);
            qvfr::mvrpass::TestEnd();
            auto askedFor = [&](ID3D11Resource* r) {
                for (auto& [res, n] : g_asked)
                    if (res == r && n == 3) return true;
                return false;
            };
            bool others = false;
            for (auto& [res, n] : g_asked) others |= res != eng1.color.Get() && res != eng1.lin.Get();
            k5.asked = askedFor(eng1.color.Get()) && askedFor(eng1.lin.Get()) && !others;
            if (sr) {  // the scene clones' arrays, nothing of the game's
                auto sceneFor = [&](ID3D11Resource* r) {
                    return std::find(g_sceneAsked.begin(), g_sceneAsked.end(), r) != g_sceneAsked.end();
                };
                bool otherScene = false;
                for (ID3D11Resource* r : g_sceneAsked) otherScene |= r != eng1.color.Get() && r != eng1.lin.Get();
                k5.asked = g_asked.empty() && sceneFor(eng1.color.Get()) && sceneFor(eng1.lin.Get()) && !otherScene;
            } else {
                k5.asked = k5.asked && g_sceneAsked.empty();
            }
            // Frame 2: the arrays (slices 1 and 2 start as garbage).
            D3D11_RENDER_TARGET_VIEW_DESC av{};
            av.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            av.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            av.Texture2DArray = {0, 0, 3};
            D3D11_RENDER_TARGET_VIEW_DESC al = av;
            al.Format = DXGI_FORMAT_R32_FLOAT;
            ComPtr<ID3D11RenderTargetView> allC, allL;
            dev->CreateRenderTargetView(a3.color.Get(), &av, &allC);
            dev->CreateRenderTargetView(a3.lin.Get(), &al, &allL);
            if (allC) ctx->ClearRenderTargetView(allC.Get(), kGarbage);
            if (allL) ctx->ClearRenderTargetView(allL.Get(), kGarbage);
            Spoil(oc);
            Spoil(eng1);
            if (sr) {
                g_k5f = &a3;
                g_k5fArrays = true;
            } else {
                g_s.game = a3;
                g_k5 = &a3;
            }
            qvfr::mvrpass::TestSetup(ctx.Get(), g_vtOuter, g_vtBuild, sr ? &K5bSrClone : &K5bClone, &JitterOf);
            qvfr::mvrpass::TestNative(sr ? &NoArrays : &K5bIsArray, &AskRecord, sr ? &K5bSrSlice : &K5bSlice);
            qvfr::mvrpass::OnFrameStart(true);
            qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
            qvfr::mvrpass::SetWindow(1, true, sx, ox2, sy, oy, kW, kH);
            for (int e = 0; e < 2; ++e) {
                outerPass(e);
                k5.st[e] = qvfr::mvrpass::TestGet();
                k5.o[e][0] = Read(oc.color.Get());
                k5.o[e][1] = Read(oc.lin.Get());
                k5.o[e][2] = Read(oc.depth.Get());
                k5.o[e][3] = Read(oc.mask.Get());
                if (e == 0) {
                    k5.slice1L[0] = Read(a3.color.Get(), 1);
                    k5.slice1L[1] = Read(a3.lin.Get(), 1);
                }
            }
            for (int e = 0; e < 2; ++e) {
                qvfr::mvrpass::FocusGroup(e, true);
                ctx->OMSetRenderTargets(0, nullptr, nullptr);
                FakeTask focusE{g_vtOuter};
                if (qvfr::mvrpass::BeforeTask((uint8_t*)&g_build, 2 + e)) Finish(g_build);
                k5.skip[e] = qvfr::mvrpass::BeforeTask((uint8_t*)&focusE, 2 + e);
                if (k5.skip[e]) Finish(focusE);
                k5.stF[e] = qvfr::mvrpass::TestGet();
                k5.d[e] = Read(a3.depth.Get());
            }
            k5.slice1[0] = Read(a3.color.Get(), 1);
            k5.slice1[1] = Read(a3.lin.Get(), 1);
            k5.slice2[0] = Read(a3.color.Get(), 2);
            k5.slice2[1] = Read(a3.lin.Get(), 2);
            qvfr::mvrpass::TestEnd();
            qvfr::mvrpass::TestNative(&IsArrayTarget, &WantArrayTarget);
            qvfr::mvrpass::TestSceneSlices(nullptr);
            qvfr::mvrpass::TestSetup(ctx.Get(), g_vtOuter, g_vtBuild, &CloneOf, &JitterOf);
            qvfr::mvrpass::TestOriginal(nullptr);
            if (sr) {
                qvfr::mvrpass::SetSrActive(false);
                qvfr::mvrpass::SetSceneSizes(0, 0, 0, 0);
            }
            qvfr::mvrpass::SetSizes(0, 0, 0, 0, 0, 0);
            g_k5 = nullptr;
            g_k5e = nullptr;
            g_k5f = nullptr;
            g_k5fArrays = false;
            g_s.game = keep;
            g_oc = Targets{};
            g_outerT = nullptr;
            g_outerCam = nullptr;
            g_outerW = kW;
            g_outerH = kH;
        }
        return k5;
    };
    const K5bRun k5 = runK5b(false), k5s = runK5b(true);
    if (refC.empty() || refFC.empty() || gC.empty() || fC.empty() || fM.empty() || gM.empty() || s1.empty()) {
        printf("MVR pass: read-back failed\n");
        return 1;
    }

    // Outer: as drawn without MVR.
    int outerC = 0, outerL = 0, outerD = 0, outerM = 0, magenta0 = 0, magenta1 = 0;
    for (size_t i = 0; i < refC.size(); ++i) {
        outerC += gC[i] != refC[i];
        outerL += gL[i] != refL[i];
        outerD += gD[i] != refD[i];
        magenta0 += gC[i] == kMagenta;
        magenta1 += s1[i] == kMagenta;
    }
    for (size_t i = 0; i < refM.size(); ++i) outerM += gM[i] != refM[i];
    // Focus: the grid as drawn straight with focus's projection and jitter.
    const uint32_t clear = Pack(kClear);
    int covered = 0, cOff = 0, cBig = 0, lOff = 0, dOff = 0;
    double dMax = 0;
    for (size_t i = 0; i < refFC.size(); ++i) {
        covered += refFC[i] != clear;
        const int d = ChannelDiff(fC[i], refFC[i]);
        cOff += d > 0;
        cBig += d > 2;
        lOff += std::fabs(AsFloat(fL[i]) - AsFloat(refFL[i])) > 1e-4f;
        const double dd = std::fabs((double)AsFloat(fD[i]) - (double)AsFloat(refFD[i]));
        dOff += dd > 1e-5;  // MVR's sub-pixel snapping: a few 1e-6 on the tilted quads
        if (refFD[i] != 0x3F800000u && fD[i] != 0x3F800000u) dMax = std::max(dMax, dd);
    }
    // Diagnosis: depth and linear depth bit for bit, and ours - own fitted as own's slope times a shift (px).
    int dBits = 0, lBits = 0;
    double sxx = 0, sxy = 0, syy = 0, sxd = 0, syd = 0;
    for (size_t i = 0; i < refFD.size(); ++i) {
        dBits += fD[i] != refFD[i];
        lBits += fL[i] != refFL[i];
    }
    for (UINT y = 1; y + 1 < kFH; ++y)
        for (UINT x = 1; x + 1 < kFW; ++x) {
            auto at = [&](UINT xx, UINT yy) { return (double)AsFloat(refFD[(size_t)yy * kFW + xx]); };
            const double o = at(x, y), l = at(x - 1, y), r = at(x + 1, y), up = at(x, y - 1), dn = at(x, y + 1);
            if (o >= 1 || l >= 1 || r >= 1 || up >= 1 || dn >= 1) continue;
            const double ax = r - o, bx = o - l, ay = dn - o, by = o - up;
            if (std::fabs(ax - bx) > 0.5 * (std::fabs(ax) + std::fabs(bx)) + 1e-7 ||
                std::fabs(ay - by) > 0.5 * (std::fabs(ay) + std::fabs(by)) + 1e-7)
                continue;
            const double gx = 0.5 * (ax + bx), gy = 0.5 * (ay + by);
            const double dd = (double)AsFloat(fD[(size_t)y * kFW + x]) - o;
            sxx += gx * gx;
            sxy += gx * gy;
            syy += gy * gy;
            sxd += gx * dd;
            syd += gy * dd;
        }
    const double det = sxx * syy - sxy * sxy;
    const double shiftX = det > 0 ? (sxd * syy - syd * sxy) / det : 0, shiftY = det > 0 ? (syd * sxx - sxd * sxy) / det : 0;
    printf("  diagnosis: focus depth %d px and linear depth %d px differ bit for bit; ours - own as a shift (%.5f, %.5f) "
           "px of own's slope\n", dBits, lBits, shiftX, shiftY);
    {  // row offset check: how many pixels of ours equal own at (x, y + dy) bit for bit
        int match[5] = {};
        for (int dy = -2; dy <= 2; ++dy)
            for (UINT y = 2; y + 2 < kFH; ++y)
                for (UINT x = 0; x < kFW; ++x) {
                    const uint32_t o = refFD[(size_t)(y + dy) * kFW + x], v = fD[(size_t)y * kFW + x];
                    match[dy + 2] += o == v && o != 0x3F800000u;
                }
        int matchX[5] = {};
        for (int dx = -2; dx <= 2; ++dx)
            for (UINT y = 0; y < kFH; ++y)
                for (UINT x = 2; x + 2 < kFW; ++x) {
                    const uint32_t o = refFD[(size_t)y * kFW + x + dx], v = fD[(size_t)y * kFW + x];
                    matchX[dx + 2] += o == v && o != 0x3F800000u;
                }
        printf("  diagnosis: ours(x, y) == own(x, y + dy) for dy -2..2: %d %d %d %d %d; own(x + dx, y) for dx -2..2: %d %d "
               "%d %d %d\n", match[0], match[1], match[2], match[3], match[4], matchX[0], matchX[1], matchX[2], matchX[3],
               matchX[4]);
    }
    int nOff = 0;
    for (size_t i = 0; i < refFC.size() && i < nC.size(); ++i) nOff += ChannelDiff(nC[i], refFC[i]) > 0;
    // Focus mask: outer's read in the window (bilinear) vs the module's; focus's own only reported.
    const float scaleU = (float)(1 / sx), scaleV = (float)(1 / sy);
    const float originU = (float)((1 - 1 / sx - ox / sx) / 2), originV = (float)((1 - 1 / sy + oy / sy) / 2);
    double mMax = 0, ownMax = 0;
    for (UINT y = 0; y < kFMH; ++y)
        for (UINT x = 0; x < kFMW; ++x) {
            const float u = originU + (x + 0.5f) / kFMW * scaleU, v = originV + (y + 0.5f) / kFMH * scaleV;
            const float want = Bilinear(gM, kMW, kMH, u, v);
            const size_t i = (size_t)y * kFMW + x;
            mMax = std::max(mMax, (double)std::fabs(Half(fM[i]) - want));
            ownMax = std::max(ownMax, (double)std::fabs(Half(fM[i]) - Half(refFM[i])));
        }
    const int px = (int)(kFW * kFH);
    // Third frame: outer as without MVR, focus clones as in the first frame.
    int lateOuter = 0, lateBig = 0, lateDepth = 0;
    for (size_t i = 0; i < refC.size() && i < lC.size(); ++i) lateOuter += lC[i] != refC[i] || lD[i] != refD[i];
    for (size_t i = 0; i < refFC.size() && i < lfC.size(); ++i) {
        lateBig += ChannelDiff(lfC[i], refFC[i]) > 2;
        lateDepth += std::fabs((double)AsFloat(lfD[i]) - (double)AsFloat(refFD[i])) > 1e-5;
    }

    // The texture mip bias of the draws the pass shares between the views.
    struct MipRun {
        std::vector<float> draws, tail;
        float before = 0, after = 0;
        uint64_t parts = 0;
    };
    const bool mipMade = g_mip.Install(dev.Get());
    auto runMip = [&](bool mvr, bool bindFirst, float outer, float focus, bool ini) {
        namespace smp = qvfr::samplers;
        MipRun r;
        const uint64_t parts0 = smp::TestSharedParts();
        g_mip.on = mipMade;
        g_mip.draws.clear();
        g_mip.tail.clear();
        g_bindFirst = bindFirst;
        qvfr::mvrpass::OnFrameStart(mvr);
        smp::SetViewBias(true, ini, outer, focus);
        qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
        smp::BeginGroup(0, ctx.Get());
        if (bindFirst)
            ctx->OMSetRenderTargets(0, nullptr, nullptr);
        else
            BindG(g_s.game);
        g_mip.Bind(ctx.Get(), MipBiasProbe::kBefore);
        g_mip.Bind(ctx.Get(), MipBiasProbe::kInside);
        r.before = MipBiasProbe::Now(ctx.Get());
        if (!qvfr::mvrpass::BeforeTask((uint8_t*)&g_outer, 0)) RunTask(g_outer);
        qvfr::mvrpass::AfterTask((uint8_t*)&g_outer);
        r.after = MipBiasProbe::Now(ctx.Get());
        smp::EndGroup();
        r.draws = g_mip.draws;
        r.tail = g_mip.tail;
        r.parts = smp::TestSharedParts() - parts0;
        qvfr::mvrpass::TestEnd();
        g_mip.on = false;
        return r;
    };
    const MipRun mipA = runMip(true, false, -2.0f, -1.0f, true), mipB = runMip(true, true, -2.0f, -1.0f, true),
                 mipLive = runMip(true, true, -1.5f, -0.5f, true), mipZero = runMip(true, true, -2.0f, -1.0f, false),
                 mipLow = runMip(true, true, -1.0f, -2.0f, true), mipOff = runMip(false, true, -2.0f, -1.0f, true);
    std::vector<float> mipFocus;  // focus's own pass in its group
    {
        g_mip.on = mipMade;
        g_mip.draws.clear();
        qvfr::samplers::BeginGroup(2, ctx.Get());
        g_mip.Bind(ctx.Get(), MipBiasProbe::kBefore);
        DrawG(g_s.focus, g_s.camFocus.Get(), kFW, kFH, false);
        qvfr::samplers::EndGroup();
        mipFocus = g_mip.draws;
        g_mip.on = false;
        qvfr::samplers::SetViewBias(false, true, 0, 0);
    }
    auto mipAs = [](const MipRun& r, float outer, float shared, uint64_t parts) {
        return r.before == outer && MipBiasProbe::All(r.draws, 2, shared) && MipBiasProbe::All(r.tail, 1, outer) &&
               r.after == outer && r.parts == parts;
    };
    const bool mipOk = mipMade && mipAs(mipA, -2.0f, -1.0f, 1) && mipAs(mipB, -2.0f, -1.0f, 1) &&
                       mipAs(mipLive, -1.5f, -0.5f, 1) && mipAs(mipZero, 0.0f, 0.0f, 1) &&
                       mipAs(mipLow, -1.0f, -1.0f, 1) &&
                       mipAs(mipOff, -2.0f, -2.0f, 0) && MipBiasProbe::All(mipFocus, 2, -1.0f);

    int warnings = 0;
    if (info) {
        for (UINT64 i = 0, n = info->GetNumStoredMessages(); i < n; ++i) {
            SIZE_T size = 0;
            info->GetMessage(i, nullptr, &size);
            std::vector<char> buf(size);
            auto* msg = (D3D11_MESSAGE*)buf.data();
            if (FAILED(info->GetMessage(i, msg, &size)) || msg->Severity > D3D11_MESSAGE_SEVERITY_WARNING) continue;
            ++warnings;
            printf("D3D11 debug layer: %.*s\n", (int)msg->DescriptionByteLength, msg->pDescription);
        }
    }

    // The grid's three draws, two of them with per-instance data.
    const bool instOk = st.inst == g_smokeInstancing && st.viewDraws == (g_smokeInstancing ? 3u : 0u) &&
                        st.twinDraws == (g_smokeInstancing ? 2u : 0u);
    const bool countsOk = vsPatched && instOk && !outerSkip && st.passes == 1 && st.stashValid && st.stashed == 3 &&
                          st.masks == 1 && st.mapFailures == 0 && st.patchedSets >= 1 && st.plainSets == 2 &&
                          st.cbRebinds == 1 && st.copiedBack == 3 && st.viewsFailures == 0 && st.jitterKnown &&
                          !st.faulted && buildSkip && focusSkip && buildRuns1 == 0 && focusRuns1 == 0 &&
                          focusFinish == 2 && sunMasks && sunMasksOver && st2.fills == 1 && st2.failures == 0 && st2.focusSkipped == 2;
    const bool outerOk = outerC == 0 && outerL == 0 && outerD == 0 && outerM == 0 && magenta0 > 0 && magenta1 == 0 &&
                         !slot3;
    // Edge pixels may round differently (M times the outer position against the focus projection).
    const bool focusOk = covered > px / 2 && cBig * 200 <= px && lOff * 100 <= px && dOff * 200 <= px && mMax < 0.01;
    const bool jitterOk = noJitter && nOff > 2 * cOff;
    const bool lateOk = !lateOuterSkip && st3.lateStart && st3.stashValid && st3.stashed == 3 && st3.clears >= 3 &&
                        st3.mapFailures == 0 && st3.jitterKnown && lateFinish == 2 && lateRuns == 0 &&
                        st4.focusSkipped == 2 && lC.size() == refC.size() && lfC.size() == refFC.size() &&
                        lateOuter == 0 && lateBig * 200 <= px && lateDepth * 200 <= px;
    int biasIn = 0, biasOut = 0, biasFar = 0;
    for (size_t i = 0; i < refFD.size() && i < bD.size(); ++i) {
        if (refFD[i] == 0x3F800000u) {
            biasFar += bD[i] != 0x3F800000u;
            continue;
        }
        if (fD[i] == 0x3F800000u) continue;
        const int64_t steps = (int64_t)bD[i] - (int64_t)fD[i];  // against ours without the bias (frame 1)
        (steps == 32 ? biasIn : biasOut) += 1;
    }
    const bool biasOk = biasSkipBuild && biasSkipFocus && bD.size() == refFD.size() && biasIn > 0 &&
                        biasOut * 200 <= px && biasFar == 0;
    // Slope (against ours without it): never nearer, farther where the surface slopes, at most the slope plus margin.
    int slMoved = 0, slNearer = 0, slFar = 0, slTooFar = 0;
    for (size_t i = 0; i < fD.size() && i < slD.size(); ++i) {
        if (fD[i] == 0x3F800000u) {
            slFar += slD[i] != 0x3F800000u;
            continue;
        }
        const int64_t steps = (int64_t)slD[i] - (int64_t)fD[i];
        slNearer += steps < 0;
        slMoved += steps > 2;
        float r, d;
        memcpy(&r, &fD[i], 4);
        memcpy(&d, &slD[i], 4);
        slTooFar += d - r > 0.01f;  // the grid's depth slope per pixel is far below that
    }
    const bool slopeOk = slD.size() == refFD.size() && slNearer == 0 && slFar == 0 && slTooFar == 0 &&
                         slMoved * 2 > biasIn;
    // Dilation (3 x 3 farthest + 32 steps) against focus's own depth: never nearer, so its later LESS_EQUAL passes keep all
    // of its own surfaces; own's sky stays sky.
    int dlNearer = 0, dlNearerPlain = 0, dlSkyLost = 0, dlCovered = 0;
    int64_t dlMaxSteps = 0;
    for (size_t i = 0; i < refFD.size() && i < dlD.size(); ++i) {
        if (refFD[i] == 0x3F800000u) {
            dlSkyLost += dlD[i] != 0x3F800000u;
            continue;
        }
        ++dlCovered;
        if (AsFloat(dlD[i]) < AsFloat(refFD[i])) {
            ++dlNearer;
            dlMaxSteps = std::max<int64_t>(dlMaxSteps, (int64_t)refFD[i] - (int64_t)dlD[i]);
        }
        dlNearerPlain += AsFloat(fD[i]) < AsFloat(refFD[i]);
    }
    const bool dilateOk = dlD.size() == refFD.size() && dlCovered > 0 && dlNearer == 0 && dlSkyLost == 0;
    int owBig = 0;
    for (size_t i = 0; i < refFC.size() && i < owC.size(); ++i) owBig += ChannelDiff(owC[i], refFC[i]) > 2;
    const bool owOk = !owSkipBuild && !owSkipFocus && g_buildRuns == owBuild + 1 && g_focusRuns == owFocus + 1 &&
                      st5.fills == 1 && st5.focusSkipped == 0 && owC.size() == refFC.size() && owBig * 200 <= px;
    int viaStashDiff = 0;
    const bool sizesOk = sC.size() == fC.size() && sL.size() == fL.size() && sD.size() == fD.size() && sM.size() == fM.size();
    if (sizesOk) {
        for (size_t i = 0; i < fC.size(); ++i) viaStashDiff += sC[i] != fC[i];
        for (size_t i = 0; i < fL.size(); ++i) viaStashDiff += sL[i] != fL[i];
        for (size_t i = 0; i < fD.size(); ++i) viaStashDiff += sD[i] != fD[i];
        for (size_t i = 0; i < fM.size(); ++i) viaStashDiff += sM[i] != fM[i];
    }
    const bool directOk = st.direct == 3 && st8.direct == 0 && st8.stashValid && st8.stashed == 3 && stashSkip &&
                          st9.fills == 1 && st9.failures == 0 && sizesOk && viaStashDiff == 0;
    // B17: the pass asked for the three outer-size targets (not the 1/4 mask); with the arrays slice 0 is the game's as
    // without MVR and focus's clones are the first frame's bit for bit, without copies (ninth) and with them (tenth).
    auto differ = [](const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
        if (a.empty() || a.size() != b.size()) return 1 << 30;
        int d = 0;
        for (size_t i = 0; i < a.size(); ++i) d += a[i] != b[i];
        return d;
    };
    auto asked = [&](ID3D11Resource* r) { return std::find(wanted.begin(), wanted.end(), r) != wanted.end(); };
    const bool wantOk = wanted.size() == 3 && asked(plainGame.color.Get()) && asked(plainGame.lin.Get()) &&
                        asked(plainGame.depth.Get());
    int nOuter[2] = {}, nFocus[2] = {};
    bool nCounts[2] = {};
    for (int m = 0; m < 2; ++m) {
        nOuter[m] = differ(nGC[m], refC) + differ(nGL[m], refL) + differ(nGD[m], refD) + differ(nGM[m], refM);
        nFocus[m] = differ(nFC[m], fC) + differ(nFL[m], fL) + differ(nFD[m], fD) + differ(nFM[m], fM);
        nCounts[m] = stN[m].stashValid && stN[m].stashed == 3 && stN[m].mapFailures == 0 &&
                     stN[m].native == (m == 0 ? 3u : 0u) && stN[m].copiedBack == (m == 0 ? 0u : 3u) && nSkip[m] &&
                     stNF[m].fills == 1 && stNF[m].failures == 0;
    }
    const bool nativeOk = arraysMade && wantOk && nCounts[0] && nCounts[1] && nOuter[0] == 0 && nOuter[1] == 0 &&
                          nFocus[0] == 0 && nFocus[1] == 0;
    // B20 K2 and S2.2: outer's clones as without MVR and focus's targets as focus's own pass (view 0 goes through M_0
    // now: edge pixels may round differently, as view 1's), the mask as outer's read in the window. The refused VS's
    // quad draws at outer's viewport: exact.
    bool cornerOk = true;
    std::string cornerText;
    for (const CornerRun& r : kRuns) {
        int kOC = 0, kOBig = 0, kOL = 0, kOD = 0, kMag = 0, kMagRef = 0, kCov = 0, kBig = 0, kLOff = 0, kDOff = 0;
        double kMaskMax = 0, kODMax = 0, kOMMax = 0;
        const bool kRead = r.made && !r.c.empty() && !r.refC.empty() && !r.fc.empty() && !r.refFC.empty() &&
                           !r.fm.empty() && r.c.size() == r.refC.size() && r.d.size() == r.refD.size() &&
                           r.m.size() == r.refM.size() && r.fc.size() == r.refFC.size();
        if (kRead) {
            for (size_t i = 0; i < r.c.size(); ++i) {
                kOC += r.c[i] != r.refC[i];
                kOBig += ChannelDiff(r.c[i], r.refC[i]) > 2;
                kOL += std::fabs(AsFloat(r.l[i]) - AsFloat(r.refL[i])) > 1e-4f;
                const double dd = std::fabs((double)AsFloat(r.d[i]) - (double)AsFloat(r.refD[i]));
                kOD += dd > 1e-5;
                kODMax = std::max(kODMax, dd);
                kMag += r.c[i] == kMagenta;
                kMagRef += r.refC[i] == kMagenta;
            }
            for (size_t i = 0; i < r.m.size(); ++i)
                kOMMax = std::max(kOMMax, (double)std::fabs(Half(r.m[i]) - Half(r.refM[i])));
            for (size_t i = 0; i < r.refFC.size(); ++i) {
                kCov += r.refFC[i] != clear;
                kBig += ChannelDiff(r.fc[i], r.refFC[i]) > 2;
                kLOff += std::fabs(AsFloat(r.fl[i]) - AsFloat(r.refFL[i])) > 1e-4f;
                kDOff += std::fabs((double)AsFloat(r.fd[i]) - (double)AsFloat(r.refFD[i])) > 1e-5;
            }
            const UINT mw = r.fw / 4, mh = r.fh / 4;
            for (UINT y = 0; y < mh; ++y)
                for (UINT x = 0; x < mw; ++x) {
                    const float u = originU + (x + 0.5f) / mw * scaleU, v = originV + (y + 0.5f) / mh * scaleV;
                    kMaskMax = std::max(kMaskMax, (double)std::fabs(Half(r.fm[(size_t)y * mw + x]) -
                                                                    Bilinear(r.m, r.ow / 4, r.oh / 4, u, v)));
                }
        }
        const qvfr::mvrpass::TestState& kSt = r.st;
        const int kPx = (int)(r.fw * r.fh), kOPx = (int)(r.ow * r.oh);
        const bool one = kRead && kSt.corner == !r.same && kSt.sr == r.sr && kSt.sw == r.sw && kSt.sh == r.sh &&
                         kSt.stashValid && kSt.stashed == 3 && kSt.masks == 1 && kSt.mapFailures == 0 &&
                         kSt.oddViewports == 0 && kSt.copiedBack == 3 && kSt.plainSets == 2 && kSt.native == 0 &&
                         r.skipBuild && r.skipFocus && r.st2.fills == 1 && r.st2.failures == 0 && kOBig * 200 <= kOPx &&
                         kOL * 100 <= kOPx && kOD * 200 <= kOPx && kOMMax < 0.01 && kMag > 0 && kMag == kMagRef &&
                         kCov > kPx / 2 && kBig * 200 <= kPx && kLOff * 100 <= kPx && kDOff * 200 <= kPx &&
                         kMaskMax < 0.01;
        // B20 K3: focus L ran early, the focus group skipped SSAO and lights too. B20 K4: focus R's run is wanted as well
        // (the smoke's fake clones need no twins; with focus at the game's size they stand for the identity set).
        const bool earlyOne =
            !r.early || (r.earlyL && r.earlyBegan && r.earlyR && r.skipSsao && r.skipPhase2);
        cornerOk = cornerOk && one && earlyOne;
        std::string earlyText;
        if (r.early) {
            earlyText = std::string("; B20 K3 early run: focus L ") + (r.earlyBegan ? "ran" : r.earlyL ? "NOT BEGUN" : "REFUSED") +
                        ", then outer R's pass; focus R " + (r.earlyR ? "wanted" : "REFUSED") + " (" +
                        (r.earlyR ? "B20 K4" : r.earlyRWhy ? r.earlyRWhy : "no reason") + "); the focus group's SSAO " +
                        (r.skipSsao ? "skipped" : "RUN") + ", lights " + (r.skipPhase2 ? "skipped" : "RUN") + " (" +
                        (earlyOne ? "OK" : "WRONG") + ")";
        }
        char b[1800];
        snprintf(b, sizeof(b),
                 "  %s corner layout (outer %ux%u, focus %ux%u%s): %s, slices %ux%u, stash %s (%u targets, %u masks), "
                 "copied back %u, viewports of other sizes %u, unpatched VS sets %u; outer's clones vs without MVR: "
                 "color %d px differ (%d by > 2), linear depth %d px, depth %d px off (max %.2g), mask max %.4f, refused "
                 "VS quad %d px (without MVR %d); focus %s, its targets vs focus's own pass: %d px covered, color %d px "
                 "by > 2, linear depth %d px, depth %d px off; mask vs outer's in the window max %.4f (%s)%s\n",
                 r.same ? "one size," : r.early ? (r.sr ? "B20 K3 + DLSS SR" : "B20 K3") : r.sr ? "S2.2 DLSS SR" : "B20 K2", r.ow, r.oh, r.fw, r.fh,
                 r.sr ? ", their render sizes" : " = the game's", kSt.corner ? "on" : "OFF", kSt.sw, kSt.sh,
                 kSt.stashValid ? "valid" : "INVALID", kSt.stashed, kSt.masks, kSt.copiedBack, kSt.oddViewports,
                 kSt.plainSets, kOC, kOBig, kOL, kOD, kODMax, kOMMax, kMag, kMagRef,
                 r.skipBuild && r.skipFocus ? "skipped" : "RUN", kCov, kBig, kLOff, kDOff, kMaskMax,
                 one ? "OK" : "WRONG", earlyText.c_str());
        cornerText += b;
    }
    // B20 K5b: outer's clones after each outer pass as without MVR (view 0 through M_0: edge pixels may round
    // differently), slice 1 as outer L's pass left it after outer R's, slices 1 and 2 and the game's depth as each focus's
    // own pass (focus R's window differs from focus L's).
    auto bigColor = [](const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
        if (a.empty() || a.size() != b.size()) return 1 << 30;
        int n = 0;
        for (size_t i = 0; i < a.size(); ++i) n += ChannelDiff(a[i], b[i]) > 2;
        return n;
    };
    auto offFloat = [](const std::vector<uint32_t>& a, const std::vector<uint32_t>& b, double tol) {
        if (a.empty() || a.size() != b.size()) return 1 << 30;
        int n = 0;
        for (size_t i = 0; i < a.size(); ++i) n += std::fabs((double)AsFloat(a[i]) - (double)AsFloat(b[i])) > tol;
        return n;
    };
    auto maskMax = [](const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
        if (a.empty() || a.size() != b.size()) return 1.0;
        double m = 0;
        for (size_t i = 0; i < a.size(); ++i) m = std::max(m, (double)std::fabs(Half(a[i]) - Half(b[i])));
        return m;
    };
    auto evalK5b = [&](const K5bRun& r5, bool sr, std::string& text) {
        const int k5Px = (int)(r5.fw * r5.fh), k5OPx = (int)(r5.ow * r5.oh);
        bool k5Outer = r5.made;
        int k5OBig[2] = {}, k5OL[2] = {}, k5OD[2] = {};
        double k5OM[2] = {};
        for (int e = 0; e < 2 && r5.made; ++e) {
            k5OBig[e] = bigColor(r5.o[e][0], r5.refO[0]);
            k5OL[e] = offFloat(r5.o[e][1], r5.refO[1], 1e-4);
            k5OD[e] = offFloat(r5.o[e][2], r5.refO[2], 1e-5);
            k5OM[e] = maskMax(r5.o[e][3], r5.refO[3]);
            k5Outer = k5Outer && k5OBig[e] * 200 <= k5OPx && k5OL[e] * 100 <= k5OPx && k5OD[e] * 200 <= k5OPx &&
                      k5OM[e] < 0.01;
        }
        const int k5Kept = r5.made ? differ(r5.slice1[0], r5.slice1L[0]) + differ(r5.slice1[1], r5.slice1L[1]) : 1 << 30;
        int k5FC[2] = {}, k5FL[2] = {}, k5FD[2] = {};
        const std::vector<uint32_t>* k5Slices[2][2] = {{&r5.slice1[0], &r5.slice1[1]}, {&r5.slice2[0], &r5.slice2[1]}};
        bool k5Focus = r5.made;
        for (int e = 0; e < 2 && r5.made; ++e) {
            k5FC[e] = bigColor(*k5Slices[e][0], r5.refF[e][0]);
            k5FL[e] = offFloat(*k5Slices[e][1], r5.refF[e][1], 1e-4);
            k5FD[e] = offFloat(r5.d[e], r5.refF[e][2], 1e-5);
            k5Focus = k5Focus && k5FC[e] * 200 <= k5Px && k5FL[e] * 100 <= k5Px && k5FD[e] * 200 <= k5Px;
        }
        const int k5Moved = r5.made ? bigColor(r5.refF[0][0], r5.refF[1][0]) : 0;  // the two windows' own passes differ
        const qvfr::mvrpass::TestState* k5S = r5.st;
        const bool k5Counts = k5S[0].corner && k5S[0].sw == r5.fw && k5S[0].sh == r5.fh && k5S[0].stashValid &&
                              k5S[0].stashed == 3 && k5S[0].direct == 3 && k5S[0].sliceDirect == 2 &&
                              k5S[0].mapFailures == 0 && k5S[0].copiedBack == 3 && k5S[0].native == 0 &&
                              k5S[1].stashValid && k5S[1].stashed == 3 && k5S[1].direct == 3 && k5S[1].sliceDirect == 2 &&
                              k5S[1].mapFailures == 0 && k5S[1].copiedBack == 3 && k5S[1].viewsFailures == 0 &&
                              r5.skip[0] && r5.skip[1] && r5.stF[1].fills == 2 && r5.stF[1].failures == 0;
        const bool k5Ok = r5.made && r5.asked && k5Counts && k5Outer && k5Kept == 0 && k5Focus && k5Moved * 10 > k5Px / 10;
        char b[2048];
        snprintf(b, sizeof(b), "  B20 K5b G-buffer colors as focus's slices%s (outer %ux%u, focus %ux%u%s): arrays "
               "asked for %s; "
               "outer L / R: stash %u / %u targets, direct %u / %u (in their slice %u / %u), copied back %u / %u, map "
               "failures %u / %u; outer's clones vs without MVR: color %d / %d px by > 2, linear depth %d / %d, depth %d / %d "
               "px off, mask max %.4f / %.4f; slice 1 after outer R's pass vs after outer L's %d px; focus L / R %s / %s, "
               "fills %u (failed %u), slices 1 / 2 vs each focus's own pass: color %d / %d px by > 2, linear depth %d / %d, "
               "the game's depth %d / %d px off (the windows' own passes differ in %d px) (%s)\n",
               sr ? " with DLSS SR" : "", r5.ow, r5.oh, r5.fw, r5.fh,
               sr ? ", their render sizes" : " = the game's",
               r5.asked ? (sr ? "focus's scene clones of color and linear depth" : "color and linear depth (three slices)") : "WRONG", k5S[0].stashed,
               k5S[1].stashed, k5S[0].direct, k5S[1].direct - k5S[0].direct, k5S[0].sliceDirect,
               k5S[1].sliceDirect - k5S[0].sliceDirect, k5S[0].copiedBack, k5S[1].copiedBack, k5S[0].mapFailures,
               k5S[1].mapFailures, k5OBig[0], k5OBig[1], k5OL[0], k5OL[1], k5OD[0], k5OD[1], k5OM[0], k5OM[1], k5Kept,
               r5.skip[0] ? "skipped" : "RUN", r5.skip[1] ? "skipped" : "RUN", r5.stF[1].fills, r5.stF[1].failures, k5FC[0],
               k5FC[1], k5FL[0], k5FL[1], k5FD[0], k5FD[1], k5Moved, k5Ok ? "OK" : "WRONG");
        text = b;
        return k5Ok;
    };
    std::string k5Text, k5sText;
    const bool k5Ok = evalK5b(k5, false, k5Text);
    const bool k5sOk = evalK5b(k5s, true, k5sText);
    const bool ok = countsOk && outerOk && focusOk && jitterOk && lateOk && owOk && biasOk && slopeOk && dilateOk &&
                    directOk && nativeOk && cornerOk && k5Ok && k5sOk && slotOk && mipOk && !warnings;
    printf("MVR pass: %s; outer pass %u, stash %s (%u targets, %u masks), binds %u, clears %u, map failures %u, VS sets "
           "patched %u / unpatched %u, slot 3 rebinds %u, copied back %u, SetMultiViewMode failures %u, jitter %s; "
           "focus: build %s, pass %s (runs %d / %d, Finish %d), fills %u (failed %u) (%s)\n",
           ok ? "PASS" : "FAIL", st.passes, st.stashValid ? "valid" : "INVALID", st.stashed, st.masks, st.binds,
           st.clears, st.mapFailures, st.patchedSets, st.plainSets, st.cbRebinds, st.copiedBack, st.viewsFailures,
           st.jitterKnown ? "moved" : "UNKNOWN", buildSkip ? "skipped" : "RUN", focusSkip ? "skipped" : "RUN",
           buildRuns1, focusRuns1, focusFinish, st2.fills, st2.failures, countsOk ? "OK" : "WRONG");
    printf("  outer vs the pass without MVR: color %d, linear depth %d, depth %d, mask %d px differ; refused VS quad "
           "%d px in the game's color, %d in slice 1; VS slot 3 %s (%s)\n",
           outerC, outerL, outerD, outerM, magenta0, magenta1, !slot3 ? "the game's binding (cleared by the pass)" : "WRONG",
           outerOk ? "OK" : "WRONG");
    printf("  focus clones vs focus's own pass (%ux%u, its jitter): %d px covered, color %d px differ (%d by > 2), "
           "linear depth %d px, depth %d px off (max %.2g); mask vs outer's in the window max %.4f (vs focus's own "
           "%.3f) (%s)\n",
           kFW, kFH, covered, cOff, cBig, lOff, dOff, dMax, mMax, ownMax, focusOk ? "OK" : "WRONG");
    printf("  B15: corners straight into the clones %u of 3 targets (first frame); through the stash %u straight, focus "
           "%s, fills %u, clones (color, linear depth, depth, mask) %d px differ from straight (%s)\n",
           st.direct, st8.direct, stashSkip ? "skipped" : "RUN", st9.fills, viaStashDiff, directOk ? "OK" : "WRONG");
    printf("  B17: arrays asked for %zu targets (%s); the game's own two-slice arrays: targets %u, copied back %u, outer "
           "slice 0 vs without MVR %d px, clones vs the first frame %d px; with mvr_native_targets off: targets %u, "
           "copied back %u, outer %d px, clones %d px (%s)\n",
           wanted.size(), wantOk ? "color, linear depth, depth" : "WRONG", stN[0].native, stN[0].copiedBack, nOuter[0],
           nFocus[0], stN[1].native, stN[1].copiedBack, nOuter[1], nFocus[1], nativeOk ? "OK" : "WRONG");
    printf("%s", cornerText.c_str());
printf("%s%s", k5Text.c_str(), k5sText.c_str());
    printf("  MVR's slots: the VS on constant buffer 3 %s; its frame: MVR passes %u, draws with it %llu; next frame: MVR "
           "%s, passes %u (%s)\n",
           slotMarked ? "refused and marked" : "NOT MARKED", slotPasses, (unsigned long long)slotDraws,
           slotOff ? "off" : "STILL ON", slotOffPasses, slotOk ? "OK" : "WRONG");
    auto mipText = [](const MipRun& r) {
        char b[256];
        snprintf(b, sizeof(b), "before %.3f, shared draws %s, mask %s, after %.3f", r.before,
                 MipBiasProbe::Text(r.draws).c_str(), MipBiasProbe::Text(r.tail).c_str(), r.after);
        return std::string(b);
    };
    printf("  texture mip bias, outer -2, focus -1 (sampler %s): %s; targets bound in the task: %s; changed to -1.5 and "
           "-0.5: %s; mip_bias=0: %s; outer -1, focus -2: %s; without MVR: %s; focus's own pass %s (%s)\n",
           mipMade ? "made" : "NOT MADE", mipText(mipA).c_str(), mipText(mipB).c_str(), mipText(mipLive).c_str(),
           mipText(mipZero).c_str(), mipText(mipLow).c_str(), mipText(mipOff).c_str(),
           MipBiasProbe::Text(mipFocus).c_str(), mipOk ? "OK" : "WRONG");
    printf("  without the jitter fix (next frame, offset %s): focus color %d px differ, with it %d (%s)\n",
           noJitter ? "unknown" : "STILL KNOWN", nOff, cOff, jitterOk ? "OK" : "WRONG");
    printf("  game's order (nothing bound before outer's task): MVR part %s, stash %s (%u targets), clears %u, map "
           "failures %u; outer %d px differ; focus skipped %u, clones color %d px by > 2, depth %d px off (%s)\n",
           st3.lateStart ? "started at the first bind" : "NOT STARTED LATE", st3.stashValid ? "valid" : "INVALID",
           st3.stashed, st3.clears, st3.mapFailures, lateOuter, st4.focusSkipped, lateBig, lateDepth,
           lateOk ? "OK" : "WRONG");
    printf("  overwrite mode: focus tasks %s, fills %u, clones color %d px by > 2 (%s)\n",
           !owSkipBuild && !owSkipFocus ? "ran" : "SKIPPED", st5.fills, owBig, owOk ? "OK" : "WRONG");
    printf("  depth bias 32: focus depth %d px exactly 32 steps farther than without it, %d other, far plane changed %d (%s)\n", biasIn,
           biasOut, biasFar, biasOk ? "OK" : "WRONG");
    printf("  depth slope 1 px: %d px moved farther, %d nearer, %d too far, far plane changed %d (%s)\n", slMoved,
           slNearer, slTooFar, slFar, slopeOk ? "OK" : "WRONG");
    printf("  depth 3 x 3 farthest + 32 steps vs focus's own: nearer %d of %d px (max %lld steps; without it %d), own's sky lost %d (%s)\n",
           dlNearer, dlCovered, (long long)dlMaxSteps, dlNearerPlain, dlSkyLost, dilateOk ? "OK" : "WRONG");
    printf("  M rows [%.4f 0 0 %.4f] [0 %.4f 0 %.4f]; debug layer %s, %d warnings\n", st.rows[0][0], st.rows[0][3],
           st.rows[1][1], st.rows[1][3], debugLayer ? "on" : "not installed", warnings);
    return ok ? 0 : 1;
}
