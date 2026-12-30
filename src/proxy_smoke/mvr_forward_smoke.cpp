// --mvr-forward: gate B9c (mvr_pass.h, the forward test) on a real D3D11 device, without the game and without SteamVR
// (NVIDIA with Multi-View Rendering only; elsewhere the test reports a skip).
// The modules run as in the game: the sun effects module's hooks (CreatePixelShader for the PS patch, Draw), the VS and
// PS patches, the pass module's own VS and draw hooks; hooks on OMSetRenderTargets and the clears call the module the
// way quad's detour does. A fake CPhase3Render task of outer L draws a forward-like pass: a grid of tilted quads (a
// patched VS with outer's projection and TAA jitter, screen coordinates as the game's VS give them) whose PS reads
// globalTexture0 by Load at the screen input's pixel and gathers globalTexture2 at SV_Position (as the game's forward
// PS do, B2), with LESS_EQUAL against the depth the earlier tasks left. Fake focus clones (focus size) hold focus's
// state before its forward pass: another color, a depth with an occluder in one corner, other screen textures.
// As in the game (run of 2026-11-07 12:44), the task first binds its targets, clears a 1/2 size target and its depth,
// draws into them, and then binds the outer-size targets again for the forward draws: MVR must pause there.
// Checks:
// - outer: the game's color and depth equal the same pass drawn without MVR, bit for bit, the 1/2 size target too
//   (drawn with one view into the game's own target);
// - view 1: the corner of slice 1 (the module's stash) equals focus's own pass drawn straight into the clones with the
//   focus projection, focus's jitter and its screen textures (edge pixels may round differently): the copy-in of the
//   clones (color and depth), the screen inputs' map, the screen textures in t21..t25 and their UV scale;
// - the clones are not changed by outer's pass; the comparison after focus's own pass runs;
// - the module's counters and the debug layer (its linkage report for SV_RenderTargetArrayIndex is expected);
// - B20 K4: the live pass in the corner layout (outer's clones smaller than focus at the game's size): outer's clones
//   equal its own pass, focus's engine textures equal focus's own pass (view 1's screen UV in outer's units);
// - the live pass with a draw into the 1/2 size target by a PS without screen inputs (mvr_forward_other): outer's 1/2
//   size target as without MVR, focus's 1/2 size clones as focus's own pass; with the setting off the pass falls back.
// - the texture mip bias (samplers.h) with outer L's group at -2 and focus at -1: every draw of the live pass has focus's,
//   outer's comes back after it, also when its end faults; without the live pass outer's draws keep outer's.
//   With outer at -1 and focus at -2 the live pass keeps outer's weaker -1.
// - the displays' second draw (display_redraw.h) in the corner layout, in focus's own pass and for the second eye of a
//   frame without quad views (nothing of the first eye's is left): the colour and coverage
//   equal the same draws at the output size without a jitter, with the display's texture with mip levels, behind the
//   occluder of the scene's depth nothing; a draw with a texture of a view's shape is left alone; the pass's own targets
//   are bit for bit as without it (the game's state came back).
#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <nvapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "display_redraw.h"
#include "hooks.h"
#include "late_queue.h"
#include "mip_bias_probe.h"
#include "mvr_pass.h"
#include "mvr_ps.h"
#include "mvr_vs.h"
#include "quad.h"
#include "smoke_device.h"
#include "sun_fx.h"

using Microsoft::WRL::ComPtr;

namespace {

const char kHlsl[] = R"(
cbuffer Cam : register(b0) { row_major float4x4 proj; };
cbuffer G : register(b1) { float4 viewportPixelDimensions; float4 screenSpaceDimensions; };
struct VsOut { float4 pos : SV_Position; float4 scr : TEXCOORD0; float3 vp : VIEWPOS; };
VsOut VS(uint id : SV_VertexID) {
    const float2 c[6] = {float2(0, 0), float2(1, 0), float2(0, 1), float2(0, 1), float2(1, 0), float2(1, 1)};
    uint q = id / 6, k = id % 6;
    uint qx = q % 6, qy = q / 6;
    float z = 2.0 + (float)((qx + 2 * qy) % 3) * 0.75 + c[k].x * 0.3;
    float2 t = float2(-1.2, -1.0) + (float2(qx, qy) + c[k] * 0.9) * 0.4;
    VsOut o;
    o.vp = float3(t * z, z);
    o.pos = mul(float4(o.vp, 1), proj);
    o.scr = float4(0.5 * (o.pos.x + o.pos.w), 0.5 * (o.pos.w - o.pos.y), o.pos.z, o.pos.w);
    return o;
}
Texture2D globalTexture0 : register(t3);
Texture2D<float> globalTexture2 : register(t5);
SamplerState pointSampler : register(s0);
// B12: a PS constant buffer bound at an offset (PSSetConstantBuffers1, like the game's _GLOBAL_ of the sky dome): zero at
// the buffer's start, so a restore without the offset gives a black red channel.
cbuffer Tint : register(b0) { float4 tint; };
float4 Fwd(VsOut i) : SV_Target {
    float2 uv = i.scr.xy / i.scr.w;
    // Clamped to vpd - 1 as the game's forward PS do (467 of 599 in the dump of 2026-11-14): in the corner layout
    // (B20 K4) view 1 needs focus's size there (the patch's screen constants), not outer's.
    int2 p = int2(min(uv * viewportPixelDimensions.zw, viewportPixelDimensions.zw - 1));
    float4 a = globalTexture0.Load(int3(p, 0));
    float4 g = globalTexture2.GatherRed(pointSampler, i.pos.xy * screenSpaceDimensions.zw);
    // The pixel of a dither from vpd.xy, as the game's sky dome and fading objects: view 1 needs its own pixels.
    float dither = frac(dot(floor(uv * viewportPixelDimensions.xy), float2(0.3125, 0.527778)));
    return float4(a.x * tint.x, a.y, dot(g, 0.25), 0.5 * (frac(i.vp.x) + dither));
}
// A cockpit display: a texture written at run time in t0, read with the scene's biased sampler in s0.
Texture2D displayTex : register(t0);
SamplerState displaySampler : register(s0);
float4 Disp(VsOut i) : SV_Target {
    return float4(displayTex.Sample(displaySampler, (i.vp.xy / i.vp.z + 1.2) / 2.6).rgb * 2, 1);
}
float4 VSOcc(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2(id & 1, id >> 1);
    return float4(lerp(-1.0, 0.0, uv.x), lerp(1.0, 0.0, uv.y), 0.05, 1);
}
float4 Zero(float4 p : SV_Position) : SV_Target { return 0; }
// A PS without screen inputs (the game's clouds into the 1/2 size target): its colour from the view position.
float4 Half(VsOut i) : SV_Target { return float4(frac(i.vp.x), frac(i.vp.y), i.vp.z * 0.1, 1); }
// The 1/2 size target laid over the pass's own in the same pass, as the game does with its clouds (PS 31d6b49d...).
Texture2D inputSrcTextureMap_tex : register(t0);
SamplerState inputSrcTextureMap_state : register(s0);
cbuffer Common2 : register(b12) { float4 cb12ssd : packoffset(c24); float4 cb12vpd : packoffset(c29); };
struct OverOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
OverOut VSOver(uint id : SV_VertexID) {
    OverOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float4 Over(OverOut i) : SV_Target {
    return inputSrcTextureMap_tex.Sample(inputSrcTextureMap_state, min(i.uv, cb12ssd.xy - 1.0 / cb12vpd.xy));
}
// The same read by another shader than the game's known one.
float4 Over2(OverOut i) : SV_Target { return inputSrcTextureMap_tex.Sample(inputSrcTextureMap_state, i.uv) * 0.5; }
// B13: a G-buffer PS like the game's (PS 82705): the live track map at SV_Position * ssd.zw, extrapolated by the
// screen input.
Texture2D GLOBAL_liveTrackTextureMap_tex : register(t7);
float4 Gbuf(VsOut i) : SV_Target {
    float2 s = i.pos.xy * screenSpaceDimensions.zw;
    float2 uv = s + 2.1 * (i.scr.xy / i.scr.w - s);
    float4 m = GLOBAL_liveTrackTextureMap_tex.SampleLevel(pointSampler, uv, 0);
    return float4(m.xy, 0, 1);
}
// A soft sprite as the game's light glows (PS df949316...): the vertex shader has the screen UV divided already (every corner
// has one w), and the pixel shader fades the sprite by the scene's depth at it.
struct SpriteOut { float4 pos : SV_Position; float4 uvz : TEXCOORD0; };
SpriteOut VSSprite(uint id : SV_VertexID) {
    const float2 c[6] = {float2(0, 0), float2(1, 0), float2(0, 1), float2(0, 1), float2(1, 0), float2(1, 1)};
    uint q = id / 6;
    float z = 2.0 + (float)((q % 6 + 2 * (q / 6)) % 3) * 0.75;
    SpriteOut o;
    o.pos = mul(float4((float2(-1.2, -1.0) + (float2(q % 6, q / 6) + c[id % 6] * 0.9) * 0.4) * z, z, 1), proj);
    o.uvz = float4(o.pos.xy / o.pos.w * float2(0.5, -0.5) + 0.5, 0.1 * z, 1);
    return o;
}
float4 Sprite(SpriteOut i) : SV_Target {
    int2 p = int2(min(max(floor(i.uvz.xy * screenSpaceDimensions.xy * viewportPixelDimensions.zw), 0), viewportPixelDimensions.zw - 1));
    float d = globalTexture2.Load(int3(p, 0));
    return float4(sqrt(saturate(d - i.uvz.z)), d, 0, 0);
}
// B12: a multisampled texture's samples side by side (pixel (x, y), sample s at (x * 8 + s, y)) for the read-back.
float4 VSFull(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
Texture2DMSArray<float4> msColor : register(t0);
Texture2DMSArray<float> msDepth : register(t0);
float4 UnpackC(float4 p : SV_Position) : SV_Target {
    uint2 q = uint2(p.xy);
    return msColor.Load(int3(q.x / 8, q.y, 0), q.x % 8);
}
float UnpackD(float4 p : SV_Position) : SV_Target {
    uint2 q = uint2(p.xy);
    return msDepth.Load(int3(q.x / 8, q.y, 0), q.x % 8);
}
)";
constexpr UINT kMs = 8;  // B12: MSAA 8x as the game's High

constexpr UINT kW = 96, kH = 80, kFW = 64, kFH = 48;
constexpr UINT kQuads = 30;
constexpr UINT kSlot0 = 3, kSlot2 = 5;  // the PS's registers of globalTexture0 and globalTexture2
constexpr double kX0 = -0.6, kX1 = 0.3, kY0 = -0.2, kY1 = 0.7;  // the focus window in outer NDC (y up)
const float kJitter[2] = {0.4f, -0.3f};
const float kOuterColor[4] = {0.1f, 0.2f, 0.3f, 1.0f};  // what the earlier tasks left in the forward target
const float kFocusColor[4] = {0.7f, 0.6f, 0.5f, 1.0f};
constexpr float kDepthLeft = 0.9f;

ComPtr<ID3DBlob> Compile(const char* entry, const char* target) {
    ComPtr<ID3DBlob> code, err;
    if (FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, "mvr_forward_smoke", nullptr, nullptr, entry, target,
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err))) {
        printf("D3DCompile %s: %s\n", entry, err ? (const char*)err->GetBufferPointer() : "?");
        return nullptr;
    }
    return code;
}

void OuterProj(float m[16]) {
    memset(m, 0, 16 * sizeof(float));
    const float n = 0.5f, f = 100.0f;
    m[0] = 1;
    m[5] = 1;
    m[10] = f / (f - n);
    m[11] = 1;
    m[14] = -n * f / (f - n);
}
void FocusProj(const float o[16], double sx, double ox, double sy, double oy, float m[16]) {
    memcpy(m, o, 16 * sizeof(float));
    for (int i = 0; i < 4; ++i) {
        m[i * 4 + 0] = (float)(sx * o[i * 4 + 0] + ox * o[i * 4 + 3]);
        m[i * 4 + 1] = (float)(sy * o[i * 4 + 1] + oy * o[i * 4 + 3]);
    }
}
void Jitter(float m[16], double jx, double jy) {
    m[8] += (float)jx;
    m[9] += (float)jy;
}

struct Set {  // one size: the forward target, its depth, the two screen textures, a 1/2 size target and depth
    ComPtr<ID3D11Texture2D> color, depth, gt0, gt2, half, halfDepth;
    ComPtr<ID3D11RenderTargetView> rtv, halfRtv;
    ComPtr<ID3D11DepthStencilView> dsv, halfDsv;
    ComPtr<ID3D11ShaderResourceView> srv0, srv2, halfSrv, fullSrv;
    ComPtr<ID3D11Texture2D> full;  // the same target at the set's size (the game's with MSAA)
    ComPtr<ID3D11RenderTargetView> fullRtv;
    ComPtr<ID3D11Buffer> halfCam;  // the engine divides the jitter by the size of the bound target
    ComPtr<ID3D11Buffer> cam, g, cb12;  // cb12: the PS's COMMON_BUFFER2 (screen sizes at registers 24 and 29)
    UINT w = 0, h = 0;
};

struct Scene {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ComPtr<ID3D11VertexShader> vs, vsOcc, vsSprite;
    ComPtr<ID3D11PixelShader> sprite;
    ComPtr<ID3D11PixelShader> fwd, zero, gbuf, half, over, over2;
    ComPtr<ID3D11VertexShader> vsOver;
    ComPtr<ID3D11SamplerState> linear;
    ComPtr<ID3D11BlendState> add;
    ComPtr<ID3D11Texture2D> live;  // B13: outer's live track map, texel (x, y) = its UV
    ComPtr<ID3D11ShaderResourceView> liveSrv;
    ComPtr<ID3D11DepthStencilState> ds;
    ComPtr<ID3D11RasterizerState> rs;
    ComPtr<ID3D11SamplerState> point;
    ComPtr<ID3D11Buffer> cam12;  // the game's camera constants in VS slot 12 at an offset (the jitter probe reads them)
    ComPtr<ID3D11Buffer> obj13;  // object constants in VS slot 13: worldViewProj = worldView * (1..16)
    ComPtr<ID3D11Buffer> tint0;  // PS slot 0 at byte 256 (1, 1, 1, 1), zero before it (B12)
    Set game, focus;
    ComPtr<ID3D11Texture2D> init[4];  // the start of the pass: game color, depth, focus color, depth
};
Scene g_s;
void BindTint(ID3D11DeviceContext* c);

using OMSetRenderTargetsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                                      ID3D11DepthStencilView*);
using ClearRtvFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT[4]);
using ClearDsvFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
using RSSetViewportsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
RSSetViewportsFn o_vp = nullptr;  // B20 K4: the corner layout's viewports (as the clones' hook in the game)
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
void STDMETHODCALLTYPE D_ClearRtv(ID3D11DeviceContext* c, ID3D11RenderTargetView* v, const FLOAT col[4]) {
    o_clearRtv(c, qvfr::mvrpass::MapClear(c, v, col), col);
}
void STDMETHODCALLTYPE D_ClearDsv(ID3D11DeviceContext* c, ID3D11DepthStencilView* v, UINT f, FLOAT d, UINT8 st) {
    o_clearDsv(c, qvfr::mvrpass::MapClear(c, v, f, d, st), f, d, st);
}
void STDMETHODCALLTYPE D_Vp(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* vps) {
    D3D11_VIEWPORT m[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    if (vps && n && n <= D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE) {
        memcpy(m, vps, n * sizeof(D3D11_VIEWPORT));
        if (qvfr::mvrpass::MapViewports(c, n, m)) vps = m;
    }
    o_vp(c, n, vps);
}
bool HookContext(ID3D11DeviceContext* c) {
    return qvfr::ctxhooks::Create(c, 33, (void*)D_OM, (void**)&o_om, "OMSetRenderTargets") &&
           qvfr::ctxhooks::Create(c, 50, (void*)D_ClearRtv, (void**)&o_clearRtv, "ClearRenderTargetView") &&
           qvfr::ctxhooks::Create(c, 53, (void*)D_ClearDsv, (void**)&o_clearDsv, "ClearDepthStencilView") &&
           qvfr::ctxhooks::Create(c, 44, (void*)D_Vp, (void**)&o_vp, "RSSetViewports");
}

ComPtr<ID3D11Texture2D> Tex(UINT w, UINT h, DXGI_FORMAT f, UINT bind, const void* data = nullptr, UINT pitch = 0) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = f;
    d.SampleDesc = {1, 0};
    d.BindFlags = bind;
    if (!bind) {
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    }
    D3D11_SUBRESOURCE_DATA sd{data, pitch, 0};
    ComPtr<ID3D11Texture2D> t;
    g_s.dev->CreateTexture2D(&d, data ? &sd : nullptr, &t);
    return t;
}

// Screen textures with distinct values per texel and per set (`k` = 0 outer, 1 focus).
bool MakeSet(Set& s, UINT w, UINT h, int k, const float proj[16]) {
    ID3D11Device* dev = g_s.dev;
    s.w = w;
    s.h = h;
    std::vector<float> p0((size_t)w * h * 4), p2((size_t)w * h);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            float* p = &p0[((size_t)y * w + x) * 4];
            p[0] = 0.01f * x + 0.5f * k;
            p[1] = 0.01f * y + 0.25f * k;
            p[2] = p[3] = 0;
            p2[(size_t)y * w + x] = 0.003f * x + 0.007f * y + 0.6f * k;
        }
    s.color = Tex(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    s.depth = Tex(w, h, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL);
    s.gt0 = Tex(w, h, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_SHADER_RESOURCE, p0.data(), w * 16);
    s.gt2 = Tex(w, h, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, p2.data(), w * 4);
    s.half = Tex(w / 2, h / 2, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    s.halfDepth = Tex(w / 2, h / 2, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL);
    if (!s.color || !s.depth || !s.gt0 || !s.gt2 || !s.half || !s.halfDepth) return false;
    D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = DXGI_FORMAT_D32_FLOAT;
    dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    const float g[8] = {(float)w, (float)h, (float)w, (float)h, 1, 1, 1.0f / w, 1.0f / h};
    D3D11_BUFFER_DESC bd{64, D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA cam{proj, 0, 0};
    float halfProj[16];
    memcpy(halfProj, proj, sizeof(halfProj));
    Jitter(halfProj, kJitter[0] / (w / 2) - kJitter[0] / w, kJitter[1] / (h / 2) - kJitter[1] / h);
    D3D11_SUBRESOURCE_DATA hcam{halfProj, 0, 0};
    D3D11_BUFFER_DESC gd{32, D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA gi{g, 0, 0};
    float c12[32 * 4] = {};
    memcpy(&c12[24 * 4], &g[4], 16);
    memcpy(&c12[29 * 4], &g[0], 16);
    D3D11_BUFFER_DESC c12d{sizeof(c12), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA c12i{c12, 0, 0};
    s.full = Tex(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    if (!s.full || FAILED(dev->CreateShaderResourceView(s.full.Get(), nullptr, &s.fullSrv)) ||
        FAILED(dev->CreateRenderTargetView(s.full.Get(), nullptr, &s.fullRtv)) ||
        FAILED(dev->CreateShaderResourceView(s.half.Get(), nullptr, &s.halfSrv)) ||
        FAILED(dev->CreateBuffer(&c12d, &c12i, &s.cb12)))
        return false;
    return SUCCEEDED(dev->CreateBuffer(&bd, &hcam, &s.halfCam)) &&
           SUCCEEDED(dev->CreateRenderTargetView(s.color.Get(), nullptr, &s.rtv)) &&
           SUCCEEDED(dev->CreateDepthStencilView(s.depth.Get(), &dv, &s.dsv)) &&
           SUCCEEDED(dev->CreateRenderTargetView(s.half.Get(), nullptr, &s.halfRtv)) &&
           SUCCEEDED(dev->CreateDepthStencilView(s.halfDepth.Get(), &dv, &s.halfDsv)) &&
           SUCCEEDED(dev->CreateShaderResourceView(s.gt0.Get(), nullptr, &s.srv0)) &&
           SUCCEEDED(dev->CreateShaderResourceView(s.gt2.Get(), nullptr, &s.srv2)) &&
           SUCCEEDED(dev->CreateBuffer(&bd, &cam, &s.cam)) && SUCCEEDED(dev->CreateBuffer(&gd, &gi, &s.g));
}

// The displays at the end of the pass: quads 12..23 opaque, then 18..29 added to what is there.
struct Displays {
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> index;
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv, viewSrv;  // viewSrv: a texture of a view's shape
    ComPtr<ID3D11SamplerState> biased;
};
Displays g_disp;
bool g_dispDraw = false;
int g_dispMesh = -1;  // not -1: the opaque quads by another part of the index buffer
void DrawDisplays(ID3D11DeviceContext* c, ID3D11ShaderResourceView* srv, ID3D11SamplerState* sampler) {
    c->IASetIndexBuffer(g_disp.index.Get(), DXGI_FORMAT_R16_UINT, 0);
    c->PSSetShader(g_disp.ps.Get(), nullptr, 0);
    c->PSSetShaderResources(0, 1, &srv);
    c->PSSetSamplers(0, 1, &sampler);
    c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    if (g_dispMesh < 0)
        c->DrawIndexed(12 * 6, 12 * 6, 0);
    else
        c->DrawIndexed((1 + g_dispMesh % 12) * 6, (UINT)(g_dispMesh / 12), 0);
    c->OMSetBlendState(g_s.add.Get(), nullptr, 0xFFFFFFFF);
    c->DrawIndexed(12 * 6, 18 * 6, 0);
    c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
}
bool g_halfDraw = true;  // the live mode's pass draws nothing into the 1/2 size target (as the game's, B9c run 2)
// A draw at half the set's size into the corner of the same targets (with DLSS SR the game's 298 x 250 of 597 x 501).
bool g_quarterDraw = false;
ID3D11PixelShader* g_halfPs = nullptr;  // the 1/2 size target's PS (null: the forward PS)
bool g_overFull = false;  // from a target of the set's size in place of the 1/2 size one
ID3D11PixelShader* g_overPs = nullptr;  // lays the 1/2 size target over the pass's own at its end (null: none)

// B11: the velocity fill source stands in for mvr_motion: it notes what it got and clears the target to a marker.
const float kVelMark[4] = {0.25f, -0.5f, 0, 0};
constexpr uint64_t kVelMarkBits = 0xB8003400;  // (0.25, -0.5) as R16G16_FLOAT
struct FillCall {
    int calls = 0, eye = -1;
    ID3D11Texture2D *depth = nullptr, *target = nullptr;  // compared only
    ID3D11RenderTargetView* rtv = nullptr;
};
FillCall g_fill;
bool FakeFill(ID3D11DeviceContext* c, int eye, ID3D11Texture2D* depth, UINT, ID3D11Texture2D* target, const char** why) {
    ++g_fill.calls;
    g_fill.eye = eye;
    g_fill.depth = depth;
    g_fill.target = target;
    if (g_fill.rtv) c->ClearRenderTargetView(g_fill.rtv, kVelMark);
    *why = nullptr;
    return true;
}

MipBiasProbe g_mip;

// The forward pass of one set into its targets (the game binds them inside the task).
void DrawForward(const Set& s) {
    ID3D11DeviceContext* c = g_s.ctx;
    ID3D11RenderTargetView* rtv = s.rtv.Get();
    c->OMSetRenderTargets(1, &rtv, s.dsv.Get());
    const float black[4] = {0, 0, 0, 0};
    c->ClearRenderTargetView(s.halfRtv.Get(), black);
    c->ClearDepthStencilView(s.halfDsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
    ID3D11RenderTargetView* hrtv = s.halfRtv.Get();
    c->OMSetRenderTargets(1, &hrtv, s.halfDsv.Get());
    D3D11_VIEWPORT hvp{0, 0, (float)(s.w / 2), (float)(s.h / 2), 0, 1};
    c->RSSetViewports(1, &hvp);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->IASetInputLayout(nullptr);
    c->OMSetDepthStencilState(g_s.ds.Get(), 0);
    c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    c->RSSetState(g_s.rs.Get());
    ID3D11Buffer* vcb[4] = {s.halfCam.Get(), nullptr, nullptr, nullptr};
    c->VSSetConstantBuffers(0, 4, vcb);
    ComPtr<ID3D11DeviceContext1> c1;
    if (SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&c1)))) {
        const UINT first = 16, num = 64;  // byte 256 of the buffer, 1024 bytes
        c1->VSSetConstantBuffers1(12, 1, g_s.cam12.GetAddressOf(), &first, &num);
        c->VSSetConstantBuffers(13, 1, g_s.obj13.GetAddressOf());
    }
    ID3D11Buffer* pcb[2] = {nullptr, s.g.Get()};
    c->PSSetConstantBuffers(0, 2, pcb);
    BindTint(c);
    c->PSSetShaderResources(kSlot0, 1, s.srv0.GetAddressOf());
    c->PSSetShaderResources(kSlot2, 1, s.srv2.GetAddressOf());
    c->PSSetSamplers(0, 1, g_s.point.GetAddressOf());
    c->VSSetShader(g_s.vs.Get(), nullptr, 0);
    c->PSSetShader(g_halfPs ? g_halfPs : g_s.fwd.Get(), nullptr, 0);
    if (g_halfDraw) c->Draw(kQuads * 6, 0);  // the 1/2 size target
    c->VSSetConstantBuffers(0, 1, s.cam.GetAddressOf());
    c->PSSetShader(g_s.fwd.Get(), nullptr, 0);
    c->OMSetRenderTargets(1, &rtv, s.dsv.Get());
    D3D11_VIEWPORT vp{0, 0, (float)s.w, (float)s.h, 0, 1};
    c->RSSetViewports(1, &vp);
    // The grid through the sun effects module's Draw hook, its first quad once more (same depth, LESS_EQUAL) through
    // the pass module's own DrawInstanced hook (SV_VertexID does not include the start vertex).
    g_mip.Bind(c, MipBiasProbe::kInside);
    g_mip.Draw(c);
    c->Draw(kQuads * 6, 0);
    g_mip.Draw(c);
    c->DrawInstanced(6, 1, 0, 0);
    if (g_dispDraw) {
        DrawDisplays(c, g_disp.srv.Get(), g_disp.biased.Get());
        c->PSSetShaderResources(0, 1, g_disp.viewSrv.GetAddressOf());
        c->DrawIndexed(18 * 6, 12 * 6, 0);  // over the displays
        c->PSSetShader(g_s.fwd.Get(), nullptr, 0);
        c->PSSetSamplers(0, 1, g_s.point.GetAddressOf());
        c->DrawInstanced(6, 1, 0, 0);  // the pass goes on with the state as the game knows it
    }
    if (g_quarterDraw) {
        static ComPtr<ID3D11DepthStencilState> always;  // drawn over what is there
        if (!always) {
            D3D11_DEPTH_STENCIL_DESC dd{};
            dd.DepthEnable = TRUE;
            dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
            dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
            g_s.dev->CreateDepthStencilState(&dd, &always);
        }
        D3D11_VIEWPORT qvp{0, 0, (float)(s.w / 2), (float)(s.h / 2), 0, 1};
        c->RSSetViewports(1, &qvp);
        c->OMSetDepthStencilState(always.Get(), 0);
        c->PSSetShader(g_s.half.Get(), nullptr, 0);
        c->Draw(kQuads * 6, 0);
        c->PSSetShader(g_s.fwd.Get(), nullptr, 0);
        c->OMSetDepthStencilState(g_s.ds.Get(), 0);
    }
    if (g_overPs && g_overFull) {
        ID3D11RenderTargetView* frtv = s.fullRtv.Get();
        c->ClearRenderTargetView(frtv, black);
        c->OMSetRenderTargets(1, &frtv, nullptr);
        c->PSSetShader(g_s.half.Get(), nullptr, 0);
        c->Draw(kQuads * 6, 0);
        c->OMSetRenderTargets(1, &rtv, s.dsv.Get());
    }
    if (g_overPs) {
        static ComPtr<ID3D11DepthStencilState> off;
        if (!off) {
            D3D11_DEPTH_STENCIL_DESC dd{};
            g_s.dev->CreateDepthStencilState(&dd, &off);
        }
        c->OMSetDepthStencilState(off.Get(), 0);
        c->OMSetBlendState(g_s.add.Get(), nullptr, 0xFFFFFFFF);
        c->PSSetShaderResources(0, 1, (g_overFull ? s.fullSrv : s.halfSrv).GetAddressOf());
        c->PSSetSamplers(0, 1, g_s.linear.GetAddressOf());
        c->PSSetConstantBuffers(12, 1, s.cb12.GetAddressOf());
        c->VSSetShader(g_s.vsOver.Get(), nullptr, 0);
        c->PSSetShader(g_overPs, nullptr, 0);
        c->Draw(3, 0);
        c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        c->PSSetSamplers(0, 1, g_s.point.GetAddressOf());
    }
    ID3D11ShaderResourceView* none[8] = {};
    c->PSSetShaderResources(0, 8, none);
    c->OMSetRenderTargets(0, nullptr, nullptr);
}

// The state before the forward pass: outer's color and depth as left, focus's clones with another color and an
// occluder in the top left quarter of its depth.
void MakeStart() {
    ID3D11DeviceContext* c = g_s.ctx;
    c->ClearRenderTargetView(g_s.game.rtv.Get(), kOuterColor);
    c->ClearDepthStencilView(g_s.game.dsv.Get(), D3D11_CLEAR_DEPTH, kDepthLeft, 0);
    c->ClearRenderTargetView(g_s.focus.rtv.Get(), kFocusColor);
    c->ClearDepthStencilView(g_s.focus.dsv.Get(), D3D11_CLEAR_DEPTH, kDepthLeft, 0);
    c->OMSetRenderTargets(0, nullptr, g_s.focus.dsv.Get());
    D3D11_VIEWPORT vp{0, 0, (float)kFW, (float)kFH, 0, 1};
    c->RSSetViewports(1, &vp);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    c->IASetInputLayout(nullptr);
    c->OMSetDepthStencilState(g_s.ds.Get(), 0);
    c->RSSetState(g_s.rs.Get());
    c->VSSetShader(g_s.vsOcc.Get(), nullptr, 0);
    c->PSSetShader(nullptr, nullptr, 0);
    c->Draw(4, 0);
    c->OMSetRenderTargets(0, nullptr, nullptr);
}

void Save() {
    ID3D11Texture2D* src[4] = {g_s.game.color.Get(), g_s.game.depth.Get(), g_s.focus.color.Get(), g_s.focus.depth.Get()};
    for (int i = 0; i < 4; ++i) {
        D3D11_TEXTURE2D_DESC d{};
        src[i]->GetDesc(&d);
        g_s.dev->CreateTexture2D(&d, nullptr, &g_s.init[i]);
        g_s.ctx->CopyResource(g_s.init[i].Get(), src[i]);
    }
}
void Restore() {
    ID3D11Texture2D* dst[4] = {g_s.game.color.Get(), g_s.game.depth.Get(), g_s.focus.color.Get(), g_s.focus.depth.Get()};
    for (int i = 0; i < 4; ++i) g_s.ctx->CopyResource(dst[i], g_s.init[i].Get());
}

// B12: the forward pass with MSAA 8x: its color (RGBA16F with a shader view, as the game's 15454) and depth (R32
// typeless; outer's without a shader view like the engine's, focus's clone without one either).
struct MsSet {
    ComPtr<ID3D11Texture2D> color, depth;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
};
MsSet g_msGame, g_msFocus;

// mvr_livetrack_mvr with focus's map at the game's size (clones_lt_full): the game's color and depth get these
// game-size clones in place of focus's set while g_ltFullOn.
struct FullClones {
    ComPtr<ID3D11Texture2D> color, depth;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
};
FullClones g_ltFull;
bool g_ltFullOn = false;

// Their start as focus's set's in MakeStart, at the game's size: focus's color, the occluder in the top left quarter.
bool MakeFullStart() {
    ID3D11Device* dev = g_s.dev;
    FullClones& f = g_ltFull;
    if (!f.color) {
        f.color = Tex(kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        f.depth = Tex(kW, kH, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL);
        D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT;
        dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        if (!f.color || !f.depth || FAILED(dev->CreateRenderTargetView(f.color.Get(), nullptr, &f.rtv)) ||
            FAILED(dev->CreateDepthStencilView(f.depth.Get(), &dv, &f.dsv)))
            return false;
    }
    ID3D11DeviceContext* c = g_s.ctx;
    c->ClearRenderTargetView(f.rtv.Get(), kFocusColor);
    c->ClearDepthStencilView(f.dsv.Get(), D3D11_CLEAR_DEPTH, kDepthLeft, 0);
    c->OMSetRenderTargets(0, nullptr, f.dsv.Get());
    D3D11_VIEWPORT vp{0, 0, (float)kW, (float)kH, 0, 1};
    c->RSSetViewports(1, &vp);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    c->IASetInputLayout(nullptr);
    c->OMSetDepthStencilState(g_s.ds.Get(), 0);
    c->RSSetState(g_s.rs.Get());
    c->VSSetShader(g_s.vsOcc.Get(), nullptr, 0);
    c->PSSetShader(nullptr, nullptr, 0);
    c->Draw(4, 0);
    c->OMSetRenderTargets(0, nullptr, nullptr);
    return true;
}

// Outer's live track pass that reads its own target: the grid into the game's color, then a second game-size target
// drawn with that color at the forward PS's first screen texture (a blur of a mask drawn before it).
struct SelfRead {
    ComPtr<ID3D11Texture2D> b, bFocus, bFull;  // the second target, its focus clone (at the game's size: bFull)
    ComPtr<ID3D11RenderTargetView> bRtv, bFullRtv;
    ComPtr<ID3D11ShaderResourceView> aSrv;  // the game's color
};
SelfRead g_self;
// The live track pass's targets as the game's three-slice arrays (g_s.game.color, .depth and g_self.b swapped for
// them): each is its own focus clone (slices 1 and 2).
bool g_ltSlicesOn = false;

// The fake clones module.
ID3D11Texture2D* CloneOf(ID3D11Resource* r) {
    if (g_ltSlicesOn && r) {
        for (ID3D11Texture2D* t : {g_s.game.color.Get(), g_s.game.depth.Get(), g_self.b.Get()})
            if (r == t) return t;
    }
    if (r && r == g_self.b.Get()) return g_ltFullOn ? g_self.bFull.Get() : g_self.bFocus.Get();
    if (g_ltFullOn && r && r == g_s.game.color.Get()) return g_ltFull.color.Get();
    if (g_ltFullOn && r && r == g_s.game.depth.Get()) return g_ltFull.depth.Get();
    if (r && r == g_msGame.color.Get()) return g_msFocus.color.Get();
    if (r && r == g_msGame.depth.Get()) return g_msFocus.depth.Get();
    if (r == g_s.game.color.Get()) return g_s.focus.color.Get();
    if (r == g_s.game.depth.Get()) return g_s.focus.depth.Get();
    if (r == g_s.game.gt0.Get()) return g_s.focus.gt0.Get();
    if (r == g_s.game.gt2.Get()) return g_s.focus.gt2.Get();
    if (r == g_s.game.half.Get()) return g_s.focus.half.Get();
    if (r == g_s.game.full.Get()) return g_s.focus.full.Get();
    if (r == g_s.game.halfDepth.Get()) return g_s.focus.halfDepth.Get();
    return nullptr;
}
bool JitterOf(float out[2]) {
    out[0] = kJitter[0];
    out[1] = kJitter[1];
    return true;
}

// One texture (subresource `sub`) as raw texels (8 bytes for RGBA16F, 4 for R32).
std::vector<uint64_t> Read(ID3D11Texture2D* src, UINT sub = 0) {
    D3D11_TEXTURE2D_DESC d{};
    src->GetDesc(&d);
    ComPtr<ID3D11Texture2D> st = Tex(d.Width, d.Height, d.Format, 0);
    std::vector<uint64_t> px;
    if (!st) return px;
    g_s.ctx->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, src, sub, nullptr);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(g_s.ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return px;
    const size_t texel = d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
    px.resize((size_t)d.Width * d.Height);
    for (UINT y = 0; y < d.Height; ++y)
        for (UINT x = 0; x < d.Width; ++x) {
            uint64_t v = 0;
            memcpy(&v, (const uint8_t*)m.pData + (size_t)y * m.RowPitch + x * texel, texel);
            px[(size_t)y * d.Width + x] = v;
        }
    g_s.ctx->Unmap(st.Get(), 0);
    return px;
}

float Half(uint32_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    const float v = e == 0 ? m / 1024.0f * std::pow(2.0f, -14.0f) : (1 + m / 1024.0f) * std::pow(2.0f, (float)e - 15);
    return s ? -v : v;
}
float MaxHalfDiff(uint64_t a, uint64_t b) {
    float d = 0;
    for (int i = 0; i < 4; ++i)
        d = std::max(d, std::fabs(Half((uint32_t)(a >> (16 * i)) & 0xFFFF) - Half((uint32_t)(b >> (16 * i)) & 0xFFFF)));
    return d;
}
float AsFloat(uint64_t v) {
    float f;
    const uint32_t u = (uint32_t)v;
    memcpy(&f, &u, 4);
    return f;
}

// B13: outer's G-buffer pass (the game binds and clears inside the task): the grid with the live track PS.
const float kGbufClear[4] = {0, 0, 0, 0};
void DrawGbuf(const Set& s) {
    ID3D11DeviceContext* c = g_s.ctx;
    ID3D11RenderTargetView* rtv = s.rtv.Get();
    c->OMSetRenderTargets(1, &rtv, s.dsv.Get());
    c->ClearRenderTargetView(rtv, kGbufClear);
    c->ClearDepthStencilView(s.dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
    D3D11_VIEWPORT vp{0, 0, (float)s.w, (float)s.h, 0, 1};
    c->RSSetViewports(1, &vp);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->IASetInputLayout(nullptr);
    c->OMSetDepthStencilState(g_s.ds.Get(), 0);
    c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    c->RSSetState(g_s.rs.Get());
    ID3D11Buffer* vcb[4] = {s.cam.Get(), nullptr, nullptr, nullptr};
    c->VSSetConstantBuffers(0, 4, vcb);
    ID3D11Buffer* pcb[2] = {nullptr, s.g.Get()};
    c->PSSetConstantBuffers(0, 2, pcb);
    c->PSSetShaderResources(7, 1, g_s.liveSrv.GetAddressOf());
    c->PSSetSamplers(0, 1, g_s.point.GetAddressOf());
    c->VSSetShader(g_s.vs.Get(), nullptr, 0);
    c->PSSetShader(g_s.gbuf.Get(), nullptr, 0);
    c->Draw(kQuads * 6, 0);
    ID3D11ShaderResourceView* none = nullptr;
    c->PSSetShaderResources(7, 1, &none);
    c->OMSetRenderTargets(0, nullptr, nullptr);
}

using TaskFn = void(__fastcall*)(void*);
void* g_vtPhase1[32];  // B13: outer's CPhase1Render
void* g_vtPhase3[32];
void* g_vtFocus[32];
void* g_vtDummy[32];
void* g_vtBuild3[32];  // focus's CPhase3BuildCommandThread (live mode)
void* g_vtLtRender[32];  // B19: CLiveTrackRender
void* g_vtLtBuild[32];   // B19: CLiveTrackBuildCommandThread
void* g_vtLtOuter[32];   // mvr_livetrack_mvr: outer's CLiveTrackRender (draws the forward grid into the game's set)
struct FakeTask {
    void** vt;
};
int g_finish = 0;
void __fastcall FakeFinish(void*) { ++g_finish; }
const Set* g_outerSet = nullptr;  // B20 K4: outer's clones in the corner run (null: g_s.game)
void __fastcall OuterExecute(void* task) {
    DrawForward(g_outerSet ? *g_outerSet : g_s.game);
    (*(TaskFn**)task)[0x38 / 8](task);
}
// The second draw (after DrawForward's state): `src` at the forward PS's first screen texture, into `rtv`.
void SelfReadSecond(ID3D11RenderTargetView* rtv, ID3D11ShaderResourceView* src) {
    ID3D11DeviceContext* c = g_s.ctx;
    c->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp{0, 0, (float)kW, (float)kH, 0, 1};
    c->RSSetViewports(1, &vp);
    c->PSSetShaderResources(kSlot0, 1, &src);
    c->Draw(kQuads * 6, 0);
    ID3D11ShaderResourceView* none = nullptr;
    c->PSSetShaderResources(kSlot0, 1, &none);
    c->OMSetRenderTargets(0, nullptr, nullptr);
}
void __fastcall SelfReadExecute(void* task) {
    DrawForward(g_s.game);
    SelfReadSecond(g_self.bRtv.Get(), g_self.aSrv.Get());
    (*(TaskFn**)task)[0x38 / 8](task);
}
void __fastcall FocusExecute(void* task) {
    DrawForward(g_s.focus);
    (*(TaskFn**)task)[0x38 / 8](task);
}
void __fastcall GbufExecute(void* task) {
    DrawGbuf(g_s.game);
    (*(TaskFn**)task)[0x38 / 8](task);
}
void RunTask(FakeTask& t) { (*(TaskFn**)&t)[0x48 / 8](&t); }

// late_queue.h: type 1 and 3 objects, one of type 3 low-resolution, one whose type getter is not a constant. The type 3
// entries move to the front in their order, the queue comes back as it was; an unreadable object leaves it alone.
bool LateQueueOk() {
    namespace lq = qvfr::latequeue;
    static const uint8_t code[3][6] = {
        {0xB8, 1, 0, 0, 0, 0xC3}, {0xB8, 3, 0, 0, 0, 0xC3}, {0x48, 0x8B, 0x01, 0xC3, 0xCC, 0xCC}};
    const void* vt[3][32] = {};
    for (int i = 0; i < 3; ++i) vt[i][lq::kVtType / 8] = code[i];
    struct Obj {
        const void* vt;
        uint64_t a, flags;
    };
    const uint64_t low = 1ull << 35;
    Obj o[6] = {{vt[0], 0, 0}, {vt[1], 0, low}, {vt[0], 0, low}, {vt[2], 0, 0}, {vt[1], 0, 1}, {vt[0], 0, 0}};
    std::vector<lq::Entry> q;
    for (int i = 0; i < 6; ++i) q.push_back({(uint16_t)i, 0, 0, (uint64_t)&o[i], (uint64_t)(100 + i)});
    const std::vector<lq::Entry> was = q;
    const auto same = [&] { return memcmp(q.data(), was.data(), q.size() * sizeof(lq::Entry)) == 0; };
    lq::Cut cut;
    const uint64_t begin = (uint64_t)q.data();
    bool ok = lq::CutToLate(begin, 6, cut) && cut.kept == 2 && cut.low == 1 && cut.unknown == 1 && q[0].param == 101 &&
              q[1].param == 104 && !same();
    lq::PutBack(begin, cut);
    ok &= same();
    q[5].obj = 16;
    const uint64_t bad = q[5].obj;
    ok &= !lq::CutToLate(begin, 6, cut) && q[5].obj == bad && q[0].param == 100 && q[1].param == 101;
    ok &= lq::CutToLate(begin, 0, cut) && cut.kept == 0;
    return ok;
}

// A focus group's tasks around O3's cut queue on a fake engine, through quad's executor filter. Two recordings walk the same
// queue on a worker thread, as the engine's: the forward pass's (five times over) and CPostForwardBlurRender's, which takes
// the objects with flag bits 12 and 41. The worker keeps the engine's order: its idle bit goes off before it takes the job
// from the queue, the buffer is busy only from then on.
struct FakeQueueEngine {
    static constexpr size_t kDevSize = 0xf200, kCtxSize = 0x900;
    static constexpr uint64_t kBlurBits = 0x20000001000;
    std::vector<uint8_t> dev = std::vector<uint8_t>(kDevSize), ctx = std::vector<uint8_t>(kCtxSize);
    std::vector<uint8_t> buf[2] = {std::vector<uint8_t>(0x100), std::vector<uint8_t>(0x100)};
    bool buffers = true;
    double passMs = 0.05;  // one walk of the forward recording
    std::vector<uint64_t> seen[2];  // the objects each recording took (their params)
    std::atomic<int> submitted{0}, done{0};
    std::atomic<bool> stop{false};
    std::atomic<int> job[2] = {};

    template <class T>
    volatile T& At(std::vector<uint8_t>& m, size_t off) { return *(volatile T*)(m.data() + off); }
    static void Spin(double ms) {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        do {
            YieldProcessor();
            QueryPerformanceCounter(&b);
        } while ((b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart < ms);
    }
    void Walk(int kind) {
        for (int pass = 0; pass < (kind ? 1 : 5); ++pass) {
            if (!kind) Spin(passMs);
            const auto* e = (const qvfr::latequeue::Entry*)At<uint64_t>(ctx, 0x6a0);
            const auto* end = (const qvfr::latequeue::Entry*)At<uint64_t>(ctx, 0x6a8);
            for (; e != end; ++e)
                if (!kind || (((const uint64_t*)e->obj)[2] & kBlurBits) == kBlurBits) seen[kind].push_back(e->param);
        }
    }
    void Submit(int kind) {
        job[submitted % 2] = kind;
        ++submitted;
        At<uint16_t>(dev, 0xe1d0 + 2) = (uint16_t)submitted;
    }
    void Wait(int n) {
        while (done < n) YieldProcessor();
    }
    void Worker() {
        while (!stop) {
            if (done == submitted) {
                YieldProcessor();
                continue;
            }
            const int kind = job[done % 2];
            At<uint32_t>(dev, 0xe1c0) = 0;
            Spin(0.02);
            At<uint16_t>(dev, 0xe1d0 + 0xa) = (uint16_t)(done + 1);
            Spin(0.02);
            At<uint8_t>(buf[kind], 0x98) = 1;
            Walk(kind);
            At<uint8_t>(buf[kind], 0x98) = 0;
            At<uint32_t>(dev, 0xe1c0) = 2;
            ++done;
        }
    }
};
FakeQueueEngine* g_fq = nullptr;
template <int Kind>
void __fastcall FqBuild(void*) {
    if (g_fq->buffers) g_fq->Submit(Kind);
}
template <int Kind>
void __fastcall FqRender(void*) {
    if (g_fq->buffers)
        g_fq->Wait(Kind + 1);
    else
        g_fq->Walk(Kind);
}
const char* __fastcall FqName0(void*) { return "CForwardBuildCommandThread"; }
const char* __fastcall FqName1(void*) { return "CPostForwardBlurBuildCommandThread"; }
const char* __fastcall FqName2(void*) { return "CForwardRender"; }
const char* __fastcall FqName3(void*) { return "CPostForwardBlurRender"; }

// Right after outer's CForwardRender with O3 of eye 0 in the same frame.
bool FocusQueueOk() {
    namespace lq = qvfr::latequeue;
    static const uint8_t code[2][6] = {{0xB8, 1, 0, 0, 0, 0xC3}, {0xB8, 3, 0, 0, 0, 0xC3}};
    const void* vt[2][32] = {};
    for (int i = 0; i < 2; ++i) vt[i][lq::kVtType / 8] = code[i];
    struct Obj {
        const void* vt;
        uint64_t a, flags;
    };
    const uint64_t blur = FakeQueueEngine::kBlurBits;
    Obj o[7] = {{vt[0], 0, 0}, {vt[0], 0, blur}, {vt[1], 0, 0}, {vt[0], 0, 1ull << 12}, {vt[1], 0, blur}, {vt[0], 0, blur}, {vt[0], 0, 0}};
    std::vector<lq::Entry> q;
    for (int i = 0; i < 7; ++i) q.push_back({(uint16_t)i, 0, 0, (uint64_t)&o[i], (uint64_t)(100 + i)});
    const std::vector<lq::Entry> was = q;
    const std::vector<uint64_t> late = {102, 104}, all = {101, 104, 105};
    std::vector<uint64_t> late5;
    for (int i = 0; i < 5; ++i) late5.insert(late5.end(), late.begin(), late.end());

    using Name = const char*(__fastcall*)(void*);
    const Name names[4] = {FqName0, FqName1, FqName2, FqName3};
    TaskFn* const run[4] = {(TaskFn*)&FqBuild<0>, (TaskFn*)&FqBuild<1>, (TaskFn*)&FqRender<0>, (TaskFn*)&FqRender<1>};
    static void* tv[4][32];
    FakeTask t[4];
    void* tasks[4];
    for (int i = 0; i < 4; ++i) {
        for (void*& s : tv[i]) s = (void*)&FakeFinish;
        tv[i][0x30 / 8] = (void*)names[i];
        tv[i][0x48 / 8] = (void*)run[i];
        t[i].vt = tv[i];
        tasks[i] = &t[i];
    }
    int bufVt = 0;
    bool ok = true;
    // `slow`: the forward recording takes longer than quad waits for it; the queue must then stay cut under it.
    const auto group = [&](const char* what, bool buffers, bool slow, const std::vector<uint64_t>& wantBlur) {
        bool good = false, forward = true, back = true;
        size_t took = 0;
        for (int tries = 0; tries < 5 && !good; ++tries) {  // the wait has a limit: a busy PC may pass it
            FakeQueueEngine fe;
            g_fq = &fe;
            fe.buffers = buffers;
            fe.passMs = slow ? 1.5 : 0.05;
            fe.At<uint32_t>(fe.dev, 0xf190) = 2;
            fe.At<uint32_t>(fe.dev, 0xe1c0) = 2;
            for (int k = 0; k < 2; ++k) fe.At<uint32_t>(fe.dev, 0xe1d0 + k * 0x30 + 0x24) = 0xffff;
            for (int k = 0; k < 2; ++k) {
                fe.At<uint64_t>(fe.buf[k], 0) = (uint64_t)&bufVt;
                fe.At<uint64_t>(fe.ctx, 0x820 + 8 * k) = buffers ? (uint64_t)fe.buf[k].data() : 0;
            }
            fe.At<uint32_t>(fe.ctx, 0x69c) = (uint32_t)q.size();
            fe.At<uint64_t>(fe.ctx, 0x6a0) = (uint64_t)q.data();
            fe.At<uint64_t>(fe.ctx, 0x6a8) = (uint64_t)(q.data() + q.size());
            std::thread worker([&] { fe.Worker(); });
            qvfr::quad::TestFocusTasks(0, fe.ctx.data(), fe.dev.data(), (uintptr_t)&bufVt, tasks, 4);
            fe.stop = true;
            worker.join();
            g_fq = nullptr;
            forward &= fe.seen[0] == late5;
            back &= memcmp(q.data(), was.data(), q.size() * sizeof(lq::Entry)) == 0 &&
                    fe.At<uint32_t>(fe.ctx, 0x69c) == q.size() && fe.At<uint64_t>(fe.ctx, 0x6a8) == (uint64_t)(q.data() + q.size());
            took = fe.seen[1].size();
            good = fe.seen[1] == wantBlur;
        }
        printf("  O3 focus queue, %s: the forward recording took %s, CPostForwardBlurRender's %zu of %zu objects, the queue %s after "
               "the group (%s)\n",
               what, forward ? "the late objects only" : "OTHER OBJECTS", took, wantBlur.size(), back ? "whole" : "NOT WHOLE",
               good && forward && back ? "OK" : "WRONG");
        ok &= good && forward && back;
    };
    qvfr::mvrpass::SetForwardTransparentLate(true);
    group("command buffers", true, false, all);
    group("no command buffers", false, false, all);
    group("a recording longer than the wait", true, true, {104});
    qvfr::mvrpass::SetForwardTransparentLate(false);
    return ok;
}

// The draws of outer's and focus's CPostForwardBlurRender are compared; clearly fewer in focus warn after ten frames.
int g_blurDraws = 0;
void __fastcall BlurExecute(void*) {
    g_s.ctx->PSSetShader(nullptr, nullptr, 0);
    for (int i = 0; i < g_blurDraws; ++i) g_s.ctx->Draw(0, 0);
}
bool BlurCountOk() {
    static void* tv[32];
    for (void*& s : tv) s = (void*)&FakeFinish;
    tv[0x48 / 8] = (void*)&BlurExecute;
    qvfr::mvrpass::SetPostForwardVtable((uintptr_t)tv);
    const auto pass = [&](int group, int draws) {
        g_blurDraws = draws;
        FakeTask t{tv};
        if (!qvfr::mvrpass::BeforeTask((uint8_t*)&t, group)) RunTask(t);
        qvfr::mvrpass::AfterTask((uint8_t*)&t);
    };
    const qvfr::mvrpass::TestLiveState a = qvfr::mvrpass::TestLiveGet();
    for (int i = 0; i < 12; ++i) {
        pass(0, 8);
        pass(2, 7);
    }
    const qvfr::mvrpass::TestLiveState b = qvfr::mvrpass::TestLiveGet();
    for (int i = 0; i < 10; ++i) {
        pass(0, 8);
        pass(2, 3);
    }
    const qvfr::mvrpass::TestLiveState c = qvfr::mvrpass::TestLiveGet();
    qvfr::mvrpass::SetPostForwardVtable(0);
    const bool ok = b.blurOuter - a.blurOuter == 96 && b.blurFocus - a.blurFocus == 84 && !b.blurWarned &&
                    c.blurOuter - b.blurOuter == 80 && c.blurFocus - b.blurFocus == 30 && c.blurWarned;
    printf("  O3 CPostForwardBlurRender draws outer / focus: %llu / %llu, then %llu / %llu with a warning %s (%s)\n",
           b.blurOuter - a.blurOuter, b.blurFocus - a.blurFocus, c.blurOuter - b.blurOuter, c.blurFocus - b.blurFocus,
           c.blurWarned ? "yes" : "no", ok ? "OK" : "WRONG");
    return ok;
}

// O3: outer's CForwardRender as the game's (forward map, docs/mvr_optimizations.md): the 1/2 size target's draws
// (g_fwdTHalf: 1 the pass's own fill, 2 with low-resolution objects), the transparent objects (zero PS) on the eye's
// forward color and depth, a velocity target with a draw, the pair again with a draw of the forward PS (the TAA
// resolve's place: one view).
void* g_vtFwdRender[32];
int g_fwdTHalf = 1;
ComPtr<ID3D11RenderTargetView> g_fwdTVel;
ComPtr<ID3D11DepthStencilState> g_fwdTNoWrite;  // set: the transparent objects test depth but write none
ComPtr<ID3D11DepthStencilState> g_fwdTTail;     // set: the pair's second draw without a depth test
// After the MVR part the module must not ask the clones module for a texture: it may bind with its lock held.
bool g_fwdTTailOn = false;
int g_fwdTTailAsks = 0;
bool g_fwdTSprites = false;  // the transparent objects are soft sprites, added to the picture
bool g_fwdTStop = false;     // the task ends after them
const Set* g_fwdTLate = nullptr;  // set: a low-resolution object after the resolve, into this set's 1/2 size target
void __fastcall FwdRenderExecute(void* task) {
    ID3D11DeviceContext* c = g_s.ctx;
    const Set& s = g_outerSet ? *g_outerSet : g_s.game;
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->IASetInputLayout(nullptr);
    c->OMSetDepthStencilState(g_s.ds.Get(), 0);
    c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    c->RSSetState(g_s.rs.Get());
    ID3D11Buffer* vcb[4] = {s.cam.Get(), nullptr, nullptr, nullptr};
    c->VSSetConstantBuffers(0, 4, vcb);
    c->VSSetShader(g_s.vs.Get(), nullptr, 0);
    ID3D11RenderTargetView* hrtv = s.halfRtv.Get();
    c->OMSetRenderTargets(1, &hrtv, s.halfDsv.Get());
    D3D11_VIEWPORT hvp{0, 0, (float)(s.w / 2), (float)(s.h / 2), 0, 1};
    c->RSSetViewports(1, &hvp);
    c->PSSetShader(g_s.zero.Get(), nullptr, 0);
    for (int i = 0; i < g_fwdTHalf; ++i) c->Draw(6, 0);
    ID3D11RenderTargetView* rtv = s.rtv.Get();
    c->OMSetRenderTargets(1, &rtv, s.dsv.Get());
    D3D11_VIEWPORT vp{0, 0, (float)s.w, (float)s.h, 0, 1};
    c->RSSetViewports(1, &vp);
    if (g_fwdTNoWrite) c->OMSetDepthStencilState(g_fwdTNoWrite.Get(), 0);
    if (g_fwdTSprites) {
        ID3D11Buffer* g = s.g.Get();
        c->PSSetConstantBuffers(1, 1, &g);
        c->PSSetShaderResources(kSlot2, 1, s.srv2.GetAddressOf());
        c->VSSetShader(g_s.vsSprite.Get(), nullptr, 0);
        c->PSSetShader(g_s.sprite.Get(), nullptr, 0);
        c->OMSetBlendState(g_s.add.Get(), nullptr, 0xFFFFFFFF);
    }
    g_mip.Draw(c);
    c->Draw(kQuads * 6, 0);
    c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    c->VSSetShader(g_s.vs.Get(), nullptr, 0);
    if (g_fwdTStop) return c->OMSetRenderTargets(0, nullptr, nullptr);
    c->OMSetDepthStencilState(g_s.ds.Get(), 0);
    ID3D11RenderTargetView* vel = g_fwdTVel.Get();
    c->OMSetRenderTargets(1, &vel, s.dsv.Get());
    c->Draw(6, 0);
    g_fwdTTailOn = true;
    c->OMSetRenderTargets(1, &rtv, s.dsv.Get());
    if (g_fwdTTail) c->OMSetDepthStencilState(g_fwdTTail.Get(), 0);
    ID3D11Buffer* pcb[2] = {nullptr, s.g.Get()};
    c->PSSetConstantBuffers(0, 2, pcb);
    BindTint(c);
    c->PSSetShaderResources(kSlot0, 1, s.srv0.GetAddressOf());
    c->PSSetShaderResources(kSlot2, 1, s.srv2.GetAddressOf());
    c->PSSetSamplers(0, 1, g_s.point.GetAddressOf());
    c->PSSetShader(g_s.fwd.Get(), nullptr, 0);
    g_mip.Tail(c);
    c->Draw(kQuads * 6, 0);
    ID3D11ShaderResourceView* none[8] = {};
    c->PSSetShaderResources(0, 8, none);
    if (g_fwdTLate) {
        ID3D11RenderTargetView* lrtv = g_fwdTLate->halfRtv.Get();
        c->OMSetRenderTargets(1, &lrtv, g_fwdTLate->halfDsv.Get());
        c->PSSetShader(g_s.zero.Get(), nullptr, 0);
        c->Draw(6, 0);
    }
    c->OMSetRenderTargets(0, nullptr, nullptr);
    g_fwdTTailOn = false;
    (*(TaskFn**)task)[0x38 / 8](task);
}

// ---------------------------------------------------------------- B12: MSAA

ComPtr<ID3D11Texture2D> MsTex(UINT w, UINT h, DXGI_FORMAT f, UINT bind, UINT slices) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = slices;
    d.Format = f;
    d.SampleDesc = {kMs, 0};
    d.BindFlags = bind;
    ComPtr<ID3D11Texture2D> t;
    g_s.dev->CreateTexture2D(&d, nullptr, &t);
    return t;
}

// `slices` 2: the game's own two-slice arrays (B17), with views of the engine's kind (they see slice 0).
bool MakeMsSet(MsSet& m, UINT w, UINT h, UINT depthBind, UINT slices) {
    m.color = MsTex(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, slices);
    m.depth = MsTex(w, h, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | depthBind, slices);
    if (!m.color || !m.depth) return false;
    D3D11_RENDER_TARGET_VIEW_DESC rv{};
    rv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
    D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = DXGI_FORMAT_D32_FLOAT;
    dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
    return SUCCEEDED(g_s.dev->CreateRenderTargetView(m.color.Get(), &rv, &m.rtv)) &&
           SUCCEEDED(g_s.dev->CreateDepthStencilView(m.depth.Get(), &dv, &m.dsv));
}

struct MsShaders {
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> color, depth;
};
MsShaders g_msSh;

// B12: PS slot 0 at an offset, as the game binds its constants (the module's passes must restore the range).
void BindTint(ID3D11DeviceContext* c) {
    ComPtr<ID3D11DeviceContext1> c1;
    if (FAILED(c->QueryInterface(IID_PPV_ARGS(&c1)))) return;
    const UINT first = 16, num = 16;
    c1->PSSetConstantBuffers1(0, 1, g_s.tint0.GetAddressOf(), &first, &num);
}

// How the multisampled pass starts: 0 over what the earlier tasks left, 1 binds its targets and clears all of them first
// (as a game's forward pass may), 2 clears only its depth and first draws an opaque full-screen background without depth
// writes (AMS2's forward pass with MSAA: the sky dome; mvr_ms_color_skip), 3 like 2 but outer's depth was cleared
// before the task, when only slice 0 was visible.
int g_msMode = 0;
// B20 K5a: added to the multisampled pass's viewport width (the clones' viewport fix in the game scales 2117 to
// 1996.0001: the module must still take it for outer's size).
float g_msVpExtra = 0;
bool g_msVpRaw = false;  // B20 K5a: the viewport set past the hooks (the module never sees it before the draws)
const float kMsClearColor[4] = {0.05f, 0.15f, 0.25f, 1.0f};
ComPtr<ID3D11DepthStencilState> g_msBgDs;  // depth test LESS_EQUAL, no writes (the sky dome's)
ComPtr<ID3D11PixelShader> g_msBgPs;

// The forward pass of `s` (projection, screen textures) into the multisampled targets `m`.
void DrawForwardMs(const Set& s, const MsSet& m) {
    ID3D11DeviceContext* c = g_s.ctx;
    ID3D11RenderTargetView* rtv = m.rtv.Get();
    c->OMSetRenderTargets(1, &rtv, m.dsv.Get());
    if (g_msMode == 1) c->ClearRenderTargetView(rtv, kMsClearColor);
    if (g_msMode == 1 || g_msMode == 2) c->ClearDepthStencilView(m.dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
    D3D11_VIEWPORT vp{0, 0, (float)s.w + g_msVpExtra, (float)s.h, 0, 1};
    if (g_msVpRaw && o_vp)
        o_vp(c, 1, &vp);
    else
        c->RSSetViewports(1, &vp);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->IASetInputLayout(nullptr);
    if (g_msMode >= 2) {  // the background over every sample (its old color must not matter)
        c->OMSetDepthStencilState(g_msBgDs.Get(), 0);
        c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        c->RSSetState(g_s.rs.Get());
        c->VSSetShader(g_msSh.vs.Get(), nullptr, 0);
        c->PSSetShader(g_msBgPs.Get(), nullptr, 0);
        c->Draw(3, 0);
    }
    c->OMSetDepthStencilState(g_s.ds.Get(), 0);
    c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    c->RSSetState(g_s.rs.Get());
    ID3D11Buffer* vcb[4] = {s.cam.Get(), nullptr, nullptr, nullptr};
    c->VSSetConstantBuffers(0, 4, vcb);
    ComPtr<ID3D11DeviceContext1> c1;
    if (SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&c1)))) {
        const UINT first = 16, num = 64;
        c1->VSSetConstantBuffers1(12, 1, g_s.cam12.GetAddressOf(), &first, &num);
        c->VSSetConstantBuffers(13, 1, g_s.obj13.GetAddressOf());
    }
    ID3D11Buffer* pcb[2] = {nullptr, s.g.Get()};
    c->PSSetConstantBuffers(0, 2, pcb);
    BindTint(c);
    c->PSSetShaderResources(kSlot0, 1, s.srv0.GetAddressOf());
    c->PSSetShaderResources(kSlot2, 1, s.srv2.GetAddressOf());
    c->PSSetSamplers(0, 1, g_s.point.GetAddressOf());
    c->VSSetShader(g_s.vs.Get(), nullptr, 0);
    c->PSSetShader(g_s.fwd.Get(), nullptr, 0);
    c->Draw(kQuads * 6, 0);
    c->DrawInstanced(6, 1, 0, 0);
    ID3D11ShaderResourceView* none[8] = {};
    c->PSSetShaderResources(0, 8, none);
    c->OMSetRenderTargets(0, nullptr, nullptr);
}
const Set* g_msOuter = nullptr;  // B20 K5: outer's own Set in the corner run (null: g_s.game)
void __fastcall OuterExecuteMs(void* task) {
    DrawForwardMs(g_msOuter ? *g_msOuter : g_s.game, g_msGame);
    (*(TaskFn**)task)[0x38 / 8](task);
}
void* g_vtPhase3Ms[32];

// Outer's targets as the earlier tasks left them, focus's clones with another color and the occluder in its depth.
void MakeStartMs() {
    ID3D11DeviceContext* c = g_s.ctx;
    c->ClearRenderTargetView(g_msGame.rtv.Get(), kOuterColor);
    c->ClearDepthStencilView(g_msGame.dsv.Get(), D3D11_CLEAR_DEPTH, kDepthLeft, 0);
    c->ClearRenderTargetView(g_msFocus.rtv.Get(), kFocusColor);
    c->ClearDepthStencilView(g_msFocus.dsv.Get(), D3D11_CLEAR_DEPTH, kDepthLeft, 0);
    c->OMSetRenderTargets(0, nullptr, g_msFocus.dsv.Get());
    D3D11_VIEWPORT vp{0, 0, (float)kFW, (float)kFH, 0, 1};
    c->RSSetViewports(1, &vp);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    c->IASetInputLayout(nullptr);
    c->OMSetDepthStencilState(g_s.ds.Get(), 0);
    c->RSSetState(g_s.rs.Get());
    c->VSSetShader(g_s.vsOcc.Get(), nullptr, 0);
    c->PSSetShader(nullptr, nullptr, 0);
    c->Draw(4, 0);
    c->OMSetRenderTargets(0, nullptr, nullptr);
}



// Slice `slice` of a multisampled texture, its samples side by side (kMs * width x height texels).
// Read the depth before the color: after a draw into single-sample targets the AMD driver copies a cleared multisampled
// depth with one value for all samples of a pixel.
std::vector<uint64_t> ReadMs(ID3D11Texture2D* t, UINT slice = 0) {
    std::vector<uint64_t> none;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    const bool depth = (d.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
    ComPtr<ID3D11Texture2D> src = t;
    if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
        D3D11_TEXTURE2D_DESC sd = d;
        sd.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
        src.Reset();
        if (FAILED(g_s.dev->CreateTexture2D(&sd, nullptr, &src))) return none;
        g_s.ctx->CopyResource(src.Get(), t);
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = depth ? DXGI_FORMAT_R32_FLOAT : d.Format;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
    sv.Texture2DMSArray = {slice, 1};
    ComPtr<ID3D11ShaderResourceView> srv;
    const DXGI_FORMAT outF = depth ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT;
    ComPtr<ID3D11Texture2D> out = Tex(d.Width * kMs, d.Height, outF, D3D11_BIND_RENDER_TARGET);
    ComPtr<ID3D11RenderTargetView> rtv;
    if (!out || FAILED(g_s.dev->CreateShaderResourceView(src.Get(), &sv, &srv)) ||
        FAILED(g_s.dev->CreateRenderTargetView(out.Get(), nullptr, &rtv)))
        return none;
    ID3D11DeviceContext* c = g_s.ctx;
    ID3D11RenderTargetView* r = rtv.Get();
    c->OMSetRenderTargets(1, &r, nullptr);
    D3D11_VIEWPORT vp{0, 0, (float)(d.Width * kMs), (float)d.Height, 0, 1};
    c->RSSetViewports(1, &vp);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->IASetInputLayout(nullptr);
    c->OMSetDepthStencilState(nullptr, 0);
    c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    c->RSSetState(g_s.rs.Get());
    c->VSSetShader(g_msSh.vs.Get(), nullptr, 0);
    c->PSSetShader(depth ? g_msSh.depth.Get() : g_msSh.color.Get(), nullptr, 0);
    c->PSSetShaderResources(0, 1, srv.GetAddressOf());
    c->Draw(3, 0);
    ID3D11ShaderResourceView* nsrv = nullptr;
    c->PSSetShaderResources(0, 1, &nsrv);
    c->OMSetRenderTargets(0, nullptr, nullptr);
    return Read(out.Get());
}

struct MsRun {
    qvfr::mvrpass::TestLiveState lv;
    bool ran = false;
    std::vector<uint64_t> outerC, outerD, focusC, focusD;
};
struct MsCheck {
    bool ok = false, skipped = false;
    std::string text;
};

// B12: the live forward pass (B9d) with multisampled targets, three times: (1) the module's copies, the pass draws over
// what the earlier tasks left (the corner of slice 1 gets focus's clones sample by sample); (2) outer's targets as the
// game's own two-slice arrays (B17 for MSAA) and a pass that binds and then clears all of them (no copy-in); (3) the
// copies and a pass that clears only its depth and draws a full-screen background first (the color gets no copy-in,
// mvr_ms_color_skip). Each: outer's samples bit for bit as the pass without the module, focus's clones per sample as
// focus's own pass (edges may round).
// B20 K5 (`oc`: outer's Set of the corner run, null: none): the corner layout with outer's multisampled targets as slice
// 0 of three-slice arrays at the game's size.
MsCheck RunMsaa(double sx, double ox, double sy, double oy, const Set* oc) {
    MsCheck r;
    ID3D11Device* dev = g_s.dev;
    ID3D11DeviceContext* ctx = g_s.ctx;
    ComPtr<ID3DBlob> vsCode = Compile("VSFull", "vs_5_0"), cCode = Compile("UnpackC", "ps_5_0"),
                     dCode = Compile("UnpackD", "ps_5_0"), bgCode = Compile("Zero", "ps_5_0");
    D3D11_DEPTH_STENCIL_DESC bgd{};
    bgd.DepthEnable = TRUE;
    bgd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    bgd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    UINT q = 0;
    if (FAILED(dev->CheckMultisampleQualityLevels(DXGI_FORMAT_R16G16B16A16_FLOAT, kMs, &q)) || !q) {
        r.ok = r.skipped = true;
        r.text = "no MSAA 8x for RGBA16F: SKIPPED";
        return r;
    }
    MsSet plainGame, arrGame, arr3Game;
    bool made = vsCode && cCode && dCode &&
                SUCCEEDED(dev->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr,
                                                  &g_msSh.vs)) &&
                SUCCEEDED(dev->CreatePixelShader(cCode->GetBufferPointer(), cCode->GetBufferSize(), nullptr,
                                                 &g_msSh.color)) &&
                SUCCEEDED(dev->CreatePixelShader(dCode->GetBufferPointer(), dCode->GetBufferSize(), nullptr,
                                                 &g_msSh.depth)) &&
                bgCode && SUCCEEDED(dev->CreatePixelShader(bgCode->GetBufferPointer(), bgCode->GetBufferSize(), nullptr,
                                                           &g_msBgPs)) &&
                SUCCEEDED(dev->CreateDepthStencilState(&bgd, &g_msBgDs)) &&
                MakeMsSet(plainGame, kW, kH, 0, 1) && MakeMsSet(arrGame, kW, kH, D3D11_BIND_SHADER_RESOURCE, 2) &&
                MakeMsSet(arr3Game, kW, kH, D3D11_BIND_SHADER_RESOURCE, 3) && MakeMsSet(g_msFocus, kFW, kFH, 0, 1);
    if (!made) {
        r.text = "D3D11 objects could not be made: FAIL";
        return r;
    }
    g_msGame = plainGame;
    MakeStartMs();
    ComPtr<ID3D11Texture2D> init[4];
    ID3D11Texture2D* src[4] = {g_msGame.color.Get(), g_msGame.depth.Get(), g_msFocus.color.Get(), g_msFocus.depth.Get()};
    for (int i = 0; i < 4; ++i) {
        D3D11_TEXTURE2D_DESC d{};
        src[i]->GetDesc(&d);
        dev->CreateTexture2D(&d, nullptr, &init[i]);
        ctx->CopyResource(init[i].Get(), src[i]);
    }
    // The start of the pass in `g` (slice 0 of the arrays) and focus's clones.
    auto restore = [&](MsSet& g) {
        ctx->CopySubresourceRegion(g.color.Get(), 0, 0, 0, 0, init[0].Get(), 0, nullptr);
        ctx->CopySubresourceRegion(g.depth.Get(), 0, 0, 0, 0, init[1].Get(), 0, nullptr);
        ctx->CopyResource(g_msFocus.color.Get(), init[2].Get());
        ctx->CopyResource(g_msFocus.depth.Get(), init[3].Get());
    };
    // References without the module, for both kinds of pass.
    constexpr int kRuns = 3;
    std::vector<uint64_t> refOC[kRuns], refOD[kRuns], refFC[kRuns], refFD[kRuns];
    for (int k = 0; k < kRuns; ++k) {
        g_msMode = k;
        restore(g_msGame);
        DrawForwardMs(g_s.game, g_msGame);
        refOD[k] = ReadMs(g_msGame.depth.Get());
        refOC[k] = ReadMs(g_msGame.color.Get());
        DrawForwardMs(g_s.focus, g_msFocus);
        refFD[k] = ReadMs(g_msFocus.depth.Get());
        refFC[k] = ReadMs(g_msFocus.color.Get());
    }
    memcpy(g_vtPhase3Ms, g_vtPhase3, sizeof(g_vtPhase3Ms));
    g_vtPhase3Ms[0x48 / 8] = (void*)&OuterExecuteMs;
    static ID3D11Resource* s_arr[2] = {};
    s_arr[0] = arrGame.color.Get();
    s_arr[1] = arrGame.depth.Get();
    MsRun run[kRuns];
    for (int k = 0; k < kRuns; ++k) {
        g_msMode = k;
        g_msGame = k == 1 ? arrGame : plainGame;
        restore(g_msGame);
        const qvfr::mvrpass::NativeFn isArr = [](ID3D11Resource* x) { return x && (x == s_arr[0] || x == s_arr[1]); };
        qvfr::mvrpass::TestNative(k == 1 ? isArr : nullptr, nullptr);
        qvfr::mvrpass::OnFrameStart(true);
        qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
        qvfr::mvrpass::TestForwardLive(g_vtPhase3Ms);
        FakeTask t{g_vtPhase3Ms};
        run[k].ran = !qvfr::mvrpass::BeforeTask((uint8_t*)&t, 0);
        if (run[k].ran) RunTask(t);
        qvfr::mvrpass::AfterTask((uint8_t*)&t);
        run[k].lv = qvfr::mvrpass::TestLiveGet();
        run[k].outerD = ReadMs(g_msGame.depth.Get());
        run[k].outerC = ReadMs(g_msGame.color.Get());
        run[k].focusD = ReadMs(g_msFocus.depth.Get());
        run[k].focusC = ReadMs(g_msFocus.color.Get());
        qvfr::mvrpass::TestEnd();
        qvfr::mvrpass::TestNative(nullptr, nullptr);
    }
    // B12 step 5 (mvr_ms_slices): outer's targets as three-slice arrays whose slices 1 and 2 are focus L's and focus
    // R's clones (the stand-in for clones::FocusSlice). Outer L's live pass, then outer R's in the same frame (same
    // window), for modes 1-3 (including a depth clear before the task): slice 0 as without the module after
    // each, slice 1 (focus L) as focus's own pass after outer R's pass too, slice 2 (focus R) the same; nothing copied
    // in or out; each pass clears only slice 0 and its own slice.
    static ID3D11Resource* s_arr3[2] = {};
    s_arr3[0] = arr3Game.color.Get();
    s_arr3[1] = arr3Game.depth.Get();
    struct SliceRun {
        qvfr::mvrpass::TestLiveState l, r;
        bool ran[2] = {};
        std::vector<uint64_t> outerC, outerD, s1C, s1D, s2C, s2D;
    };
    constexpr int kSliceRuns = 3;
    struct SliceCase {
        const char* label;
        int reference;
        unsigned gameClears, fallbackClears;
        bool Check(const qvfr::mvrpass::TestLiveState& pass) const {
            return pass.sliceClears == gameClears && pass.focusDepthClears == fallbackClears;
        }
    };
    constexpr SliceCase cases[kSliceRuns] = {
        {"cleared first", 1, 2, 0},
        {"depth cleared and a background first", 2, 1, 0},
        {"outer depth cleared before the task", 2, 0, 1},
    };
    SliceRun srun[kSliceRuns];
    // The corner of a slice read by ReadMs (samples side by side): kFW x kFH pixels.
    auto corner = [](const std::vector<uint64_t>& v) {
        std::vector<uint64_t> out;
        if (v.size() != (size_t)kW * kMs * kH) return out;
        for (UINT y = 0; y < kFH; ++y)
            out.insert(out.end(), v.begin() + (size_t)y * kW * kMs, v.begin() + (size_t)y * kW * kMs + kFW * kMs);
        return out;
    };
    {
        // Slices 1 and 2 start stale. In run 3 even the sky fails the depth test unless focus gets a fresh depth.
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
        rv.Texture2DMSArray = {0, 3};
        D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT;
        dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
        dv.Texture2DMSArray = {0, 3};
        ComPtr<ID3D11RenderTargetView> allR;
        ComPtr<ID3D11DepthStencilView> allD;
        dev->CreateRenderTargetView(arr3Game.color.Get(), &rv, &allR);
        dev->CreateDepthStencilView(arr3Game.depth.Get(), &dv, &allD);
        for (int k = 0; k < kSliceRuns; ++k) {
            SliceRun& m = srun[k];
            g_msMode = k + 1;
            g_msGame = arr3Game;
            if (allR) ctx->ClearRenderTargetView(allR.Get(), kFocusColor);
            if (allD) ctx->ClearDepthStencilView(allD.Get(), D3D11_CLEAR_DEPTH, g_msMode == 3 ? 0.0f : 0.5f, 0);
            restore(g_msGame);
            const qvfr::mvrpass::NativeFn isArr = [](ID3D11Resource* x) {
                return x && (x == s_arr3[0] || x == s_arr3[1]);
            };
            const qvfr::mvrpass::SliceFn slice = [](ID3D11Resource* o, int eye, uint32_t* w, uint32_t* h) -> int {
                if (!o || (o != s_arr3[0] && o != s_arr3[1])) return 0;
                if (w) *w = kFW;
                if (h) *h = kFH;
                return eye == 1 ? 2 : 1;
            };
            qvfr::mvrpass::TestNative(isArr, nullptr, slice);
            qvfr::mvrpass::OnFrameStart(true);
            qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
            qvfr::mvrpass::SetWindow(1, true, sx, ox, sy, oy, kW, kH);
            qvfr::mvrpass::TestForwardLive(g_vtPhase3Ms);
            qvfr::mvrpass::TestEarlyMark(1);
            for (int eye = 0; eye < 2; ++eye) {
                if (eye == 1) restore(g_msGame);  // outer R starts from what its earlier tasks left in slice 0
                if (g_msMode == 3) ctx->ClearDepthStencilView(g_msGame.dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
                FakeTask t{g_vtPhase3Ms};
                m.ran[eye] = !qvfr::mvrpass::BeforeTask((uint8_t*)&t, eye);
                if (m.ran[eye]) RunTask(t);
                qvfr::mvrpass::AfterTask((uint8_t*)&t);
                (eye ? m.r : m.l) = qvfr::mvrpass::TestLiveGet();
            }
            m.outerD = ReadMs(g_msGame.depth.Get());
            m.outerC = ReadMs(g_msGame.color.Get());
            m.s1D = corner(ReadMs(g_msGame.depth.Get(), 1));
            m.s1C = corner(ReadMs(g_msGame.color.Get(), 1));
            m.s2D = corner(ReadMs(g_msGame.depth.Get(), 2));
            m.s2C = corner(ReadMs(g_msGame.color.Get(), 2));
            qvfr::mvrpass::TestEnd();
            qvfr::mvrpass::TestNative(nullptr, nullptr);
        }
    }
    // B20 K5: the corner layout with MSAA. Outer (oc's size) draws into slice 0 of three-slice arrays at the game's
    // size (focus's, kFW x kFH) through views like the engine's (slice 0); the stand-in for clones::OuterSlice gives
    // outer's corner, the one for clones::FocusSlice slice 1 for focus L and 2 for focus R. Outer L's live pass, then
    // outer R's in the same frame, for the two passes that clear: slice 0's corner as outer's own pass (view 0 through
    // its gated transform rounds like view 1), slices 1 and 2 as focus's own pass, nothing copied in or out.
    struct CornerRun {
        qvfr::mvrpass::TestLiveState l, r;
        bool ran[2] = {};
        std::vector<uint64_t> refC, refD, s0C, s0D, s1C, s1D, s2C, s2D;
    };
    CornerRun crun[kSliceRuns];
    static ID3D11Resource* s_carr[2] = {};
    static UINT s_cw = 0, s_ch = 0;
    MsSet cornerArr, plainOc;
    const bool cornerMade = oc && MakeMsSet(cornerArr, kFW, kFH, D3D11_BIND_SHADER_RESOURCE, 3) &&
                            MakeMsSet(plainOc, oc->w, oc->h, 0, 1);
    // A w x h corner of a slice read by ReadMs from a texture `width` wide.
    auto cornerOf = [](const std::vector<uint64_t>& v, UINT width, UINT w, UINT h) {
        std::vector<uint64_t> out;
        if (v.size() < (size_t)width * kMs * h) return out;
        for (UINT y = 0; y < h; ++y)
            out.insert(out.end(), v.begin() + (size_t)y * width * kMs, v.begin() + (size_t)y * width * kMs + w * kMs);
        return out;
    };
    if (cornerMade) {
        s_carr[0] = cornerArr.color.Get();
        s_carr[1] = cornerArr.depth.Get();
        s_cw = oc->w;
        s_ch = oc->h;
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
        rv.Texture2DMSArray = {0, 3};
        D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT;
        dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
        dv.Texture2DMSArray = {0, 3};
        ComPtr<ID3D11RenderTargetView> allR;
        ComPtr<ID3D11DepthStencilView> allD;
        dev->CreateRenderTargetView(cornerArr.color.Get(), &rv, &allR);
        dev->CreateDepthStencilView(cornerArr.depth.Get(), &dv, &allD);
        auto startOc = [&](MsSet& m) {  // outer's targets as its earlier tasks left them
            ctx->ClearRenderTargetView(m.rtv.Get(), kOuterColor);
            ctx->ClearDepthStencilView(m.dsv.Get(), D3D11_CLEAR_DEPTH, g_msMode == 3 ? 1.0f : kDepthLeft, 0);
        };
        for (int k = 0; k < kSliceRuns; ++k) {
            CornerRun& m = crun[k];
            g_msMode = k + 1;
            startOc(plainOc);
            DrawForwardMs(*oc, plainOc);  // outer's reference: its own pass (no pass of the module runs)
            m.refD = ReadMs(plainOc.depth.Get());
            m.refC = ReadMs(plainOc.color.Get());
            if (allR) ctx->ClearRenderTargetView(allR.Get(), kFocusColor);  // slices 1 and 2 start stale
            if (allD) ctx->ClearDepthStencilView(allD.Get(), D3D11_CLEAR_DEPTH, 0.5f, 0);
            startOc(cornerArr);  // the engine's kind of view: slice 0
            const qvfr::mvrpass::NativeFn isArr = [](ID3D11Resource* x) {
                return x && (x == s_carr[0] || x == s_carr[1]);
            };
            const qvfr::mvrpass::SliceFn slice = [](ID3D11Resource* o, int eye, uint32_t* w, uint32_t* h) -> int {
                if (!o || (o != s_carr[0] && o != s_carr[1])) return 0;
                if (w) *w = kFW;
                if (h) *h = kFH;
                return eye == 1 ? 2 : 1;
            };
            const qvfr::mvrpass::OuterSliceFn outerSlice = [](ID3D11Resource* o, uint32_t* w, uint32_t* h) {
                if (!o || (o != s_carr[0] && o != s_carr[1])) return false;
                if (w) *w = s_cw;
                if (h) *h = s_ch;
                return true;
            };
            qvfr::mvrpass::TestNative(isArr, nullptr, slice, outerSlice);
            static const Set* s_ocp = nullptr;  // outer's screen textures are clones of focus's (the engine's)
            s_ocp = oc;
            qvfr::mvrpass::TestOriginal([](ID3D11Resource* r) -> ID3D11Resource* {
                if (r == s_ocp->gt0.Get()) return g_s.focus.gt0.Get();
                if (r == s_ocp->gt2.Get()) return g_s.focus.gt2.Get();
                return r;
            });
            qvfr::mvrpass::SetSizes(kFW, kFH, oc->w, oc->h, kFW, kFH);
            qvfr::mvrpass::OnFrameStart(true);
            qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kFW, kFH);
            qvfr::mvrpass::SetWindow(1, true, sx, ox, sy, oy, kFW, kFH);
            qvfr::mvrpass::TestForwardLive(g_vtPhase3Ms);
            qvfr::mvrpass::TestEarlyMark(1);
            g_msGame = cornerArr;
            g_msOuter = oc;
            g_msVpExtra = k == 0 ? 0.0001f : 0.0f;  // run 1 through the hook (scaled), run 2 past it
            g_msVpRaw = k == 1;
            for (int eye = 0; eye < 2; ++eye) {
                if (eye == 1) startOc(cornerArr);  // outer R starts from what its earlier tasks left in slice 0
                FakeTask t{g_vtPhase3Ms};
                m.ran[eye] = !qvfr::mvrpass::BeforeTask((uint8_t*)&t, eye);
                if (m.ran[eye]) RunTask(t);
                qvfr::mvrpass::AfterTask((uint8_t*)&t);
                (eye ? m.r : m.l) = qvfr::mvrpass::TestLiveGet();
            }
            g_msOuter = nullptr;
            g_msVpExtra = 0;
            g_msVpRaw = false;
            m.s0D = cornerOf(ReadMs(cornerArr.depth.Get(), 0), kFW, oc->w, oc->h);
            m.s0C = cornerOf(ReadMs(cornerArr.color.Get(), 0), kFW, oc->w, oc->h);
            m.s1D = ReadMs(cornerArr.depth.Get(), 1);
            m.s1C = ReadMs(cornerArr.color.Get(), 1);
            m.s2D = ReadMs(cornerArr.depth.Get(), 2);
            m.s2C = ReadMs(cornerArr.color.Get(), 2);
            qvfr::mvrpass::TestEnd();
            qvfr::mvrpass::TestNative(nullptr, nullptr);
            qvfr::mvrpass::TestOriginal(nullptr);
            qvfr::mvrpass::SetSizes(0, 0, 0, 0, 0, 0);
        }
    }
    g_msMode = 0;
    g_msGame = MsSet{};
    const int samples = (int)(kFW * kFH * kMs);
    bool ok = true;
    char line[1024];
    std::string text;
    for (int k = 0; k < kRuns; ++k) {
        const MsRun& m = run[k];
        const qvfr::mvrpass::TestLiveState& lv = m.lv;
        int outer = 0, cOff = 0, cBig = 0, dOff = 0, covered = 0;
        float cMax = 0;
        bool sizes = m.outerC.size() == refOC[k].size() && m.outerD.size() == refOD[k].size() &&
                     m.focusC.size() == (size_t)samples && m.focusD.size() == (size_t)samples &&
                     refFC[k].size() == (size_t)samples && refFD[k].size() == (size_t)samples && !refOC[k].empty();
        if (sizes) {
            for (size_t i = 0; i < refOC[k].size(); ++i) outer += m.outerC[i] != refOC[k][i] || m.outerD[i] != refOD[k][i];
            for (int i = 0; i < samples; ++i) {
                const float d = MaxHalfDiff(m.focusC[i], refFC[k][i]);
                cOff += d > 0;
                cBig += d > 0.02f;
                cMax = std::max(cMax, d);
                dOff += std::fabs(AsFloat(m.focusD[i]) - AsFloat(refFD[k][i])) > 1e-5f;
                covered += AsFloat(refFD[k][i]) != (k != 0 ? 1.0f : kDepthLeft);
            }
        }
        const bool counts =
            m.ran && lv.passes == 1 && lv.ok == 1 && lv.msTargets == 2 &&
            (k == 0   ? lv.copyIns == 2 && lv.clearFills == 0 && lv.colorSkips == 0 && lv.native == 0 && lv.copiedBack == 2
             : k == 1 ? lv.copyIns == 0 && lv.clearFills == 2 && lv.colorSkips == 0 && lv.native == 2 && lv.copiedBack == 0
                      : lv.copyIns == 0 && lv.clearFills == 1 && lv.colorSkips == 1 && lv.native == 0 &&
                            lv.copiedBack == 2);
        const bool runOk = sizes && counts && outer == 0 && covered > samples / 3 && cBig * 100 <= samples &&
                           dOff * 100 <= samples;
        ok = ok && runOk;
        snprintf(line, sizeof(line),
                 "  MSAA %ux (B12) %s: live pass %u, into the clones %u%s%s; targets multisampled %u, copied in %u, "
                 "cleared first %u, color without copy-in %u, as the game's arrays %u, copied back %u; outer vs without "
                 "MVR %d samples differ; "
                 "clones vs focus's own pass (%d samples, %d covered): color %d differ (%d by > 0.02, max %.4f), depth "
                 "%d off (%s)\n",
                 kMs,
                 k == 0   ? "with copies"
                 : k == 1 ? "as the game's arrays, cleared first"
                          : "with copies, depth cleared and a background first",
                 lv.passes, lv.ok, lv.why.empty() ? "" : ": ", lv.why.c_str(), lv.msTargets, lv.copyIns, lv.clearFills,
                 lv.colorSkips, lv.native,
                 lv.copiedBack, outer, samples, covered, cOff, cBig, cMax, dOff, runOk ? "OK" : "WRONG");
        text += line;
    }
    for (int k = 0; k < kSliceRuns; ++k) {
        const SliceRun& m = srun[k];
        const int ref = cases[k].reference;
        int outer = 0, covered = 0;
        int cBig[2] = {}, dOff[2] = {};
        float cMax[2] = {};
        const std::vector<uint64_t>* sc[2] = {&m.s1C, &m.s2C};
        const std::vector<uint64_t>* sd[2] = {&m.s1D, &m.s2D};
        bool sizes = m.outerC.size() == refOC[ref].size() && m.outerD.size() == refOD[ref].size() && !refOC[ref].empty() &&
                     refFC[ref].size() == (size_t)samples && refFD[ref].size() == (size_t)samples;
        for (int i = 0; i < 2; ++i) sizes = sizes && sc[i]->size() == (size_t)samples && sd[i]->size() == (size_t)samples;
        if (sizes) {
            for (size_t i = 0; i < refOC[ref].size(); ++i)
                outer += m.outerC[i] != refOC[ref][i] || m.outerD[i] != refOD[ref][i];
            for (int j = 0; j < samples; ++j) covered += AsFloat(refFD[ref][j]) != 1.0f;
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < samples; ++j) {
                    const float d = MaxHalfDiff((*sc[i])[j], refFC[ref][j]);
                    cBig[i] += d > 0.02f;
                    cMax[i] = std::max(cMax[i], d);
                    dOff[i] += std::fabs(AsFloat((*sd[i])[j]) - AsFloat(refFD[ref][j])) > 1e-5f;
                }
        }
        const bool counts = m.ran[0] && m.ran[1] && m.l.passes == 1 && m.l.ok == 1 && m.r.passes == 2 && m.r.ok == 2 &&
                            m.l.sliceTargets == 2 && m.r.sliceTargets == 2 && m.l.copyIns == 0 && m.r.copyIns == 0 &&
                            cases[k].Check(m.l) && cases[k].Check(m.r) && m.l.native == 2 &&
                            m.r.native == 2 && m.l.copiedBack == 0 && m.r.copiedBack == 0;
        bool runOk = sizes && counts && outer == 0 && covered > samples / 3;
        for (int i = 0; i < 2; ++i) runOk = runOk && cBig[i] * 100 <= samples && dOff[i] * 100 <= samples;
        ok = ok && runOk;
        snprintf(line, sizeof(line),
                 "  MSAA %ux three slices (B12 step 5) %s: passes L %u ok %u, then R %u ok %u%s%s; read in their slice "
                 "L %u / R %u, copied in %u / %u, clears of their own slices %u / %u, fallback depth clears %u / %u; "
                 "slice 0 vs without MVR %d samples "
                 "differ; vs focus's own pass (%d samples, %d covered): slice 1 (focus L, after outer R's pass) color "
                 "%d by > 0.02 (max %.4f), depth %d off; slice 2 (focus R) color %d (max %.4f), depth %d (%s)\n",
                 kMs, cases[k].label, m.l.passes, m.l.ok,
                 m.r.passes - m.l.passes, m.r.ok - m.l.ok, m.r.why.empty() ? "" : ": ", m.r.why.c_str(),
                 m.l.sliceTargets, m.r.sliceTargets, m.l.copyIns, m.r.copyIns, m.l.sliceClears, m.r.sliceClears,
                 m.l.focusDepthClears, m.r.focusDepthClears, outer,
                 samples, covered, cBig[0], cMax[0], dOff[0], cBig[1], cMax[1], dOff[1], runOk ? "OK" : "WRONG");
        text += line;
    }
    for (int k = 0; oc && k < kSliceRuns; ++k) {
        const CornerRun& m = crun[k];
        const int ref = cases[k].reference;
        const int osamples = (int)(oc->w * oc->h * kMs);
        int oC = 0, oD = 0, covered = 0;
        float oMax = 0, oDMax = 0;
        int cBig[2] = {}, dOff[2] = {};
        float cMax[2] = {};
        const std::vector<uint64_t>* sc[2] = {&m.s1C, &m.s2C};
        const std::vector<uint64_t>* sd[2] = {&m.s1D, &m.s2D};
        bool sizes = cornerMade && m.refC.size() == (size_t)osamples && m.refD.size() == (size_t)osamples &&
                     m.s0C.size() == (size_t)osamples && m.s0D.size() == (size_t)osamples &&
                     refFC[ref].size() == (size_t)samples && refFD[ref].size() == (size_t)samples;
        for (int i = 0; i < 2; ++i) sizes = sizes && sc[i]->size() == (size_t)samples && sd[i]->size() == (size_t)samples;
        if (sizes) {
            for (int i = 0; i < osamples; ++i) {
                const float d = MaxHalfDiff(m.s0C[i], m.refC[i]);
                oMax = std::max(oMax, d);
                oC += d > 2.0f / 255;
                const float dd = std::fabs(AsFloat(m.s0D[i]) - AsFloat(m.refD[i]));
                oDMax = std::max(oDMax, dd);
                oD += dd > 1e-5f;
            }
            for (int j = 0; j < samples; ++j) covered += AsFloat(refFD[ref][j]) != 1.0f;
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < samples; ++j) {
                    const float d = MaxHalfDiff((*sc[i])[j], refFC[ref][j]);
                    cBig[i] += d > 0.02f;
                    cMax[i] = std::max(cMax[i], d);
                    dOff[i] += std::fabs(AsFloat((*sd[i])[j]) - AsFloat(refFD[ref][j])) > 1e-5f;
                }
        }
        const bool counts = m.ran[0] && m.ran[1] && m.l.passes == 1 && m.l.ok == 1 && m.r.passes == 2 && m.r.ok == 2 &&
                            m.l.sliceTargets == 2 && m.r.sliceTargets == 2 && m.l.copyIns == 0 && m.r.copyIns == 0 &&
                            cases[k].Check(m.l) && cases[k].Check(m.r) && m.l.native == 2 &&
                            m.r.native == 2 && m.l.copiedBack == 0 && m.r.copiedBack == 0;
        bool runOk = sizes && counts && oC * 100 <= osamples && oD * 100 <= osamples && covered > samples / 3;
        for (int i = 0; i < 2; ++i) runOk = runOk && cBig[i] * 100 <= samples && dOff[i] * 100 <= samples;
        ok = ok && runOk;
        snprintf(line, sizeof(line),
                 "  B20 K5: MSAA %ux in the corner layout (outer %ux%u as slice 0 of three-slice arrays %ux%u) %s: "
                 "passes L %u ok %u, then R %u ok %u%s%s; read in their slice L %u / R %u, copied in %u / %u, back %u / "
                 "%u, clears of their own slices %u / %u, fallback depth clears %u / %u; "
                 "slice 0's corner vs outer's own pass: color %d samples by > "
                 "2/255 (max %.4f), depth %d off (max %.2g); vs focus's own pass (%d covered): slice 1 color %d by > "
                 "0.02 (max %.4f), depth %d off; slice 2 color %d (max %.4f), depth %d (%s)\n",
                 kMs, oc->w, oc->h, kFW, kFH, cases[k].label,
                 m.l.passes, m.l.ok, m.r.passes - m.l.passes, m.r.ok - m.l.ok, m.r.why.empty() ? "" : ": ",
                 m.r.why.c_str(), m.l.sliceTargets, m.r.sliceTargets, m.l.copyIns, m.r.copyIns, m.l.copiedBack,
                 m.r.copiedBack, m.l.sliceClears, m.r.sliceClears, m.l.focusDepthClears, m.r.focusDepthClears,
                 oC, oMax, oD, oDMax, covered, cBig[0], cMax[0],
                 dOff[0], cBig[1], cMax[1], dOff[1], runOk ? "OK" : "WRONG");
        text += line;
    }
    r.ok = ok;
    r.text = text;
    return r;
}

// mvr_outer_r_skip: outer R's four tasks are skipped after a frame whose passes went well, focus R's go as after them;
// a frame that began with the skip ends with it, and without passes in the frame before nothing is skipped.
bool OuterRSkipOk() {
    namespace mp = qvfr::mvrpass;
    auto skipped = [](void** vt, int group) {
        FakeTask t{vt};
        return mp::BeforeTask((uint8_t*)&t, group);
    };
    auto frame = [&] {
        mp::OnFrameStart(true);
        const bool gbuf = skipped(g_vtDummy, 1) && skipped(g_vtPhase1, 1);
        mp::TestEarlyMark(1);
        return gbuf && skipped(g_vtBuild3, 1) && skipped(g_vtPhase3, 1) && skipped(g_vtBuild3, 3) &&
               skipped(g_vtPhase3, 3) && !skipped(g_vtDummy, 0);
    };
    mp::OnFrameStart(true);
    mp::TestForwardLive(g_vtPhase3);
    mp::TestOuterRPasses();
    mp::OnFrameStart(true);
    mp::TestOuterRPasses();
    bool ok = !skipped(g_vtDummy, 1);  // off
    mp::SetOuterRSkip(true);
    ok = frame() && ok;
    ok = frame() && ok;
    ok = mp::TestOuterRPasses() == 2 && ok;
    mp::OnFrameStart(true);
    ok = skipped(g_vtDummy, 1) && ok;
    mp::SetOuterRSkip(false);
    ok = skipped(g_vtPhase1, 1) && ok;
    mp::OnFrameStart(true);
    ok = !skipped(g_vtDummy, 1) && !skipped(g_vtBuild3, 1) && ok;
    mp::SetOuterRSkip(true);
    mp::OnFrameStart(true);
    ok = !skipped(g_vtDummy, 1) && !skipped(g_vtBuild3, 1) && ok;
    mp::SetOuterRSkip(false);
    mp::TestEnd();
    return ok;
}

}  // namespace

int RunMvrForward() {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    bool debugLayer = false;
    if (!OpenSmokeDevice(dev, ctx, debugLayer)) return 1;
    ComPtr<ID3D11InfoQueue> info;
    if (debugLayer) dev.As(&info);
    if (!qvfr::sunfx::TestInstall(dev.Get(), ctx.Get()) || !qvfr::mvrvs::TestInstall(dev.Get())) {
        printf("MVR forward: the hooks could not be installed: SKIPPED\n");
        return 0;
    }
    if (qvfr::mvrvs::DeviceApi(dev.Get()) != SmokeApi()) {
        printf("MVR forward: %s\n", g_smokeInstancing ? "FAIL (the graphics card did not get the instanced patch)"
                                              : "no NVIDIA Multi-View Rendering on this GPU: SKIPPED");
        return g_smokeInstancing ? 1 : 0;
    }
    if (!qvfr::mvrps::TestInstall()) {
        printf("MVR forward: FAIL (the PS module could not be installed)\n");
        return 1;
    }
    // O1 step 3: every MVR draw takes its PS state from the hooks and checks it against PS*Get*.
    qvfr::mvrpass::SetStateTrack(2);
    g_s.dev = dev.Get();
    g_s.ctx = ctx.Get();
    qvfr::mvrvs::TestSetEnabled(true);
    qvfr::mvrps::TestSetEnabled(true);
    ComPtr<ID3DBlob> vsCode = Compile("VS", "vs_5_0"), occCode = Compile("VSOcc", "vs_5_0"),
                     fwdCode = Compile("Fwd", "ps_5_0"), zeroCode = Compile("Zero", "ps_5_0"),
                     gbufCode = Compile("Gbuf", "ps_5_0"), halfCode = Compile("Half", "ps_5_0"),
                     vsOverCode = Compile("VSOver", "vs_5_0"), overCode = Compile("Over", "ps_5_0"),
                     over2Code = Compile("Over2", "ps_5_0"), vsSpriteCode = Compile("VSSprite", "vs_5_0"),
                     spriteCode = Compile("Sprite", "ps_5_0");
    if (!vsCode || !occCode || !fwdCode || !zeroCode || !gbufCode || !halfCode || !vsOverCode || !overCode || !over2Code || !vsSpriteCode ||
        !spriteCode)
        return 1;
    qvfr::mvrps::TestComposite(overCode->GetBufferPointer(), overCode->GetBufferSize());
    D3D11_BLEND_DESC addDesc{};
    addDesc.RenderTarget[0] = {TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE,
                               D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL};
    bool made =
        SUCCEEDED(dev->CreateBlendState(&addDesc, &g_s.add)) &&
        SUCCEEDED(dev->CreateVertexShader(vsSpriteCode->GetBufferPointer(), vsSpriteCode->GetBufferSize(), nullptr, &g_s.vsSprite)) &&
        SUCCEEDED(dev->CreatePixelShader(spriteCode->GetBufferPointer(), spriteCode->GetBufferSize(), nullptr, &g_s.sprite)) &&
        SUCCEEDED(dev->CreateVertexShader(vsOverCode->GetBufferPointer(), vsOverCode->GetBufferSize(), nullptr, &g_s.vsOver)) &&
        SUCCEEDED(dev->CreatePixelShader(overCode->GetBufferPointer(), overCode->GetBufferSize(), nullptr, &g_s.over)) &&
        SUCCEEDED(dev->CreatePixelShader(over2Code->GetBufferPointer(), over2Code->GetBufferSize(), nullptr, &g_s.over2)) &&
        SUCCEEDED(dev->CreatePixelShader(zeroCode->GetBufferPointer(), zeroCode->GetBufferSize(), nullptr, &g_s.zero)) &&
        SUCCEEDED(dev->CreatePixelShader(halfCode->GetBufferPointer(), halfCode->GetBufferSize(), nullptr, &g_s.half)) &&
        SUCCEEDED(dev->CreatePixelShader(gbufCode->GetBufferPointer(), gbufCode->GetBufferSize(), nullptr, &g_s.gbuf)) &&
        SUCCEEDED(dev->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &g_s.vs)) &&
        SUCCEEDED(dev->CreateVertexShader(occCode->GetBufferPointer(), occCode->GetBufferSize(), nullptr, &g_s.vsOcc)) &&
        SUCCEEDED(dev->CreatePixelShader(fwdCode->GetBufferPointer(), fwdCode->GetBufferSize(), nullptr, &g_s.fwd));
    const qvfr::mvrps::Info psInfo = qvfr::mvrps::InfoOf(g_s.fwd.Get());
    const bool shadersOk = made && qvfr::mvrvs::IsPatched(g_s.vs.Get()) && psInfo.kind == qvfr::mvrps::Kind::Patched &&
                           psInfo.slot[0] == kSlot0 && psInfo.slot[2] == kSlot2 &&
                           psInfo.slot[1] == qvfr::mvrps::kNoSlot;
    const qvfr::mvrps::Info gbufInfo = qvfr::mvrps::InfoOf(g_s.gbuf.Get());
    bool gbufPsOk = made && gbufInfo.kind == qvfr::mvrps::Kind::Patched && gbufInfo.slot[qvfr::mvrps::kLiveTrack] == 7;
    for (unsigned k = 0; k < qvfr::mvrps::kLiveTrack; ++k) gbufPsOk = gbufPsOk && gbufInfo.slot[k] == qvfr::mvrps::kNoSlot;

    const double sx = 2 / (kX1 - kX0), ox = -(kX1 + kX0) / (kX1 - kX0);
    const double sy = 2 / (kY1 - kY0), oy = -(kY1 + kY0) / (kY1 - kY0);
    float po[16], pf[16];
    OuterProj(po);
    FocusProj(po, sx, ox, sy, oy, pf);
    Jitter(po, kJitter[0] / kW, kJitter[1] / kH);
    Jitter(pf, kJitter[0] / kFW, kJitter[1] / kFH);
    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable = TRUE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    D3D11_SAMPLER_DESC smp{};
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.MaxLOD = D3D11_FLOAT32_MAX;
    made = made && MakeSet(g_s.game, kW, kH, 0, po) && MakeSet(g_s.focus, kFW, kFH, 1, pf) &&
           SUCCEEDED(dev->CreateDepthStencilState(&dsd, &g_s.ds)) && SUCCEEDED(dev->CreateRasterizerState(&rd, &g_s.rs)) &&
           SUCCEEDED(dev->CreateSamplerState(&smp, &g_s.point));
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    made = made && SUCCEEDED(dev->CreateSamplerState(&smp, &g_s.linear));
    {  // camera constants at byte 256: projMatrix 1..16 at +128, cameraJitter (0.25, -0.5) at +944
        std::vector<float> cam(1024, 0.0f);
        for (int i = 0; i < 16; ++i) cam[(256 + 128) / 4 + i] = (float)(i + 1);
        cam[(256 + 944) / 4] = 0.25f;
        cam[(256 + 944) / 4 + 1] = -0.5f;
        D3D11_BUFFER_DESC cd{4096, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA ci{cam.data(), 0, 0};
        made = made && SUCCEEDED(dev->CreateBuffer(&cd, &ci, &g_s.cam12));
        // worldView: a translation (1, 2, 3) (row vectors); worldViewProj = worldView * P with P = 1..16, so the probe's
        // worldView^-1 * worldViewProj must give 1..16 again.
        const float wv[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1, 2, 3, 1};
        std::vector<float> obj(116, 0.0f);
        for (int r = 0; r < 4; ++r)
            for (int k = 0; k < 4; ++k) {
                float sum = 0;
                for (int j = 0; j < 4; ++j) sum += wv[r * 4 + j] * (float)(j * 4 + k + 1);
                obj[r * 4 + k] = sum;
            }
        memcpy(&obj[144 / 4], wv, sizeof(wv));
        D3D11_BUFFER_DESC od{464, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA oi{obj.data(), 0, 0};
        made = made && SUCCEEDED(dev->CreateBuffer(&od, &oi, &g_s.obj13));
        std::vector<float> tint(128, 0.0f);
        for (int i = 0; i < 4; ++i) tint[256 / 4 + i] = 1.0f;
        D3D11_BUFFER_DESC td{512, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA ti{tint.data(), 0, 0};
        made = made && SUCCEEDED(dev->CreateBuffer(&td, &ti, &g_s.tint0));
    }
    {  // B13: outer's live track map, a ramp (texel centres hold their UV: bilinear reads give the UV exactly)
        std::vector<float> lt((size_t)kW * kH * 4);
        for (UINT y = 0; y < kH; ++y)
            for (UINT x = 0; x < kW; ++x) {
                float* p = &lt[((size_t)y * kW + x) * 4];
                p[0] = (x + 0.5f) / kW;
                p[1] = (y + 0.5f) / kH;
                p[2] = 0;
                p[3] = 1;
            }
        g_s.live = Tex(kW, kH, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_SHADER_RESOURCE, lt.data(), kW * 16);
        made = made && g_s.live && SUCCEEDED(dev->CreateShaderResourceView(g_s.live.Get(), nullptr, &g_s.liveSrv));
    }
    if (!made) {
        printf("MVR forward: D3D11 objects could not be made\n");
        return 1;
    }

    // References without the module (MVR off: the patched shaders draw as the originals).
    MakeStart();
    Save();
    const std::vector<uint64_t> startF = Read(g_s.focus.color.Get()), startFD = Read(g_s.focus.depth.Get());
    DrawForward(g_s.game);
    const std::vector<uint64_t> refC = Read(g_s.game.color.Get()), refD = Read(g_s.game.depth.Get()),
                                refH = Read(g_s.game.half.Get());
    DrawForward(g_s.focus);
    const std::vector<uint64_t> refFC = Read(g_s.focus.color.Get()), refFD = Read(g_s.focus.depth.Get());
    // The 1/2 size target drawn by a PS without screen inputs (each run clears it first).
    g_halfPs = g_s.half.Get();
    DrawForward(g_s.game);
    const std::vector<uint64_t> refHalf = Read(g_s.game.half.Get()), refHalfD = Read(g_s.game.halfDepth.Get());
    DrawForward(g_s.focus);
    const std::vector<uint64_t> refFHalf = Read(g_s.focus.half.Get()), refFHalfD = Read(g_s.focus.halfDepth.Get());
    // The 1/2 size target laid over the pass's own in the same pass, by the known shader and by another one.
    std::vector<uint64_t> refOver[2], refFOver[2];
    for (int k = 0; k < 2; ++k) {
        g_overPs = k ? g_s.over2.Get() : g_s.over.Get();
        Restore();
        DrawForward(g_s.game);
        refOver[k] = Read(g_s.game.color.Get());
        DrawForward(g_s.focus);
        refFOver[k] = Read(g_s.focus.color.Get());
    }
    g_overFull = true;
    g_overPs = g_s.over.Get();
    Restore();
    DrawForward(g_s.game);
    const std::vector<uint64_t> refFull = Read(g_s.game.color.Get());
    DrawForward(g_s.focus);
    const std::vector<uint64_t> refFFull = Read(g_s.focus.color.Get());
    g_overFull = false;
    g_overPs = nullptr;
    g_halfPs = nullptr;
    Restore();

    if (!HookContext(ctx.Get())) {
        printf("MVR forward: context hooks could not be installed\n");
        return 1;
    }
    for (void*& p : g_vtPhase3) p = (void*)&FakeFinish;
    for (void*& p : g_vtDummy) p = (void*)&FakeFinish;
    g_vtPhase3[0x48 / 8] = (void*)&OuterExecute;
    memcpy(g_vtFocus, g_vtPhase3, sizeof(g_vtFocus));
    g_vtFocus[0x48 / 8] = (void*)&FocusExecute;
    memcpy(g_vtPhase1, g_vtDummy, sizeof(g_vtPhase1));
    g_vtPhase1[0x48 / 8] = (void*)&GbufExecute;
    qvfr::mvrpass::TestSetup(ctx.Get(), g_vtPhase1, g_vtDummy, &CloneOf, &JitterOf);
    if (!SmokeProtect(ctx.Get())) return 1;
    qvfr::mvrpass::OnFrameStart(true);
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    qvfr::mvrpass::TestForward(g_vtPhase3);
    // Outer L's CPhase3Render: nothing bound before it (the game binds inside the task).
    FakeTask outer{g_vtPhase3};
    const bool outerSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&outer, 0);
    if (!outerSkip) RunTask(outer);
    qvfr::mvrpass::AfterTask((uint8_t*)&outer);
    const qvfr::mvrpass::TestForwardState st = qvfr::mvrpass::TestForwardGet();
    const std::vector<uint64_t> gC = Read(g_s.game.color.Get()), gD = Read(g_s.game.depth.Get()),
                                gH = Read(g_s.game.half.Get());
    const std::vector<uint64_t> fAfter = Read(g_s.focus.color.Get()), fdAfter = Read(g_s.focus.depth.Get());
    std::vector<uint64_t> oursC, oursD;
    for (int k = 0; k < st.stashed; ++k) {
        ID3D11Texture2D* t = qvfr::mvrpass::TestForwardStash(k);
        if (!t) continue;
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        (d.Format == DXGI_FORMAT_R32_TYPELESS ? oursD : oursC) = Read(t);
    }
    // Focus L's own CPhase3Render (the same class, another object): the module compares after it.
    FakeTask focus{g_vtPhase3};
    const bool focusSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&focus, 2);
    if (!focusSkip) {
        focus.vt = g_vtFocus;
        RunTask(focus);
    }
    qvfr::mvrpass::AfterTask((uint8_t*)&focus);
    const qvfr::mvrpass::TestForwardState st2 = qvfr::mvrpass::TestForwardGet();
    const std::vector<uint64_t> ownC = Read(g_s.focus.color.Get());
    qvfr::mvrpass::TestEnd();
    if (refC.empty() || refFC.empty() || gC.empty() || oursC.size() != refFC.size() || oursD.size() != refFD.size()) {
        printf("MVR forward: FAIL (read-back: ours %zu / %zu px, stashed %d, why: %s)\n", oursC.size(), oursD.size(),
               st.stashed, st.why.c_str());
        return 1;
    }

    int outerC = 0, outerD = 0, outerH = 0, clonesChanged = 0;
    for (size_t i = 0; i < refC.size(); ++i) {
        outerC += gC[i] != refC[i];
        outerD += gD[i] != refD[i];
    }
    for (size_t i = 0; i < refH.size() && i < gH.size(); ++i) outerH += gH[i] != refH[i];
    for (size_t i = 0; i < startF.size(); ++i) clonesChanged += fAfter[i] != startF[i] || fdAfter[i] != startFD[i];
    // View 1 vs focus's own: covered pixels, the occluder's quarter (the copied-in depth), edge rounding.
    const uint64_t focusStart = startF[0];  // the copied-in color (top left: the occluder keeps it)
    int covered = 0, occluded = 0, occOurs = 0, cOff = 0, cBig = 0, dOff = 0, ownOff = 0;
    float cMax = 0;
    for (UINT y = 0; y < kFH; ++y)
        for (UINT x = 0; x < kFW; ++x) {
            const size_t i = (size_t)y * kFW + x;
            covered += refFC[i] != focusStart;
            if (x < kFW / 2 && y < kFH / 2) {
                occluded += refFC[i] == focusStart;
                occOurs += oursC[i] == focusStart;
            }
            const float d = MaxHalfDiff(oursC[i], refFC[i]);
            cOff += d > 0;
            cBig += d > 0.02f;
            cMax = std::max(cMax, d);
            dOff += std::fabs(AsFloat(oursD[i]) - AsFloat(refFD[i])) > 1e-5f;
            ownOff += ownC[i] != refFC[i];
        }

    // Live mode (B9d): the same pass, view 1 straight into focus's clones (the depth as MVR drew it here, to compare it
    // with focus's own), the 1/2 size clears repeated on their clones, focus's CPhase3BuildCommandThread and
    // CPhase3Render skipped; the clones it wrote noted for focus R's twins.
    Restore();
    const float mark[4] = {0.3f, 0.9f, 0.1f, 1.0f};
    ctx->ClearRenderTargetView(g_s.focus.halfRtv.Get(), mark);
    ctx->ClearDepthStencilView(g_s.focus.halfDsv.Get(), D3D11_CLEAR_DEPTH, 0.25f, 0);
    g_halfDraw = false;
    for (void*& p : g_vtBuild3) p = (void*)&FakeFinish;
    qvfr::mvrpass::SetPhase3BuildVtable((uintptr_t)g_vtBuild3);
    qvfr::mvrpass::TestDepthBias(0, 0.0f, false);
    qvfr::mvrpass::OnFrameStart(true);
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    qvfr::mvrpass::TestForwardLive(g_vtPhase3);
    FakeTask outerL{g_vtPhase3};
    const bool liveOuterSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&outerL, 0);
    if (!liveOuterSkip) RunTask(outerL);
    qvfr::mvrpass::AfterTask((uint8_t*)&outerL);
    const std::vector<uint64_t> lgC = Read(g_s.game.color.Get()), lgD = Read(g_s.game.depth.Get());
    const std::vector<uint64_t> lC = Read(g_s.focus.color.Get()), lD = Read(g_s.focus.depth.Get()),
                                lH = Read(g_s.focus.half.Get()), lHD = Read(g_s.focus.halfDepth.Get());
    // O3: outer L's CForwardRender after its live forward pass. With low-resolution objects focus's clones stay as
    // they are; then the transparent objects (zeros) go into focus's color clone as view 1, and the draws after the
    // velocity bind stay outer's (the pair's second draw puts the grid's colors back in outer only).
    int o3Zeros = 0, o3Changed = 0, o3OuterZeros = 0, o3DepthOff = 0;
    struct O3Run {
        qvfr::mvrpass::TestLiveState lv;
        std::vector<uint64_t> fc, fd, gc, gd;
    };
    O3Run o3m1, o3m2, o3m2c, o3m2w, o3m1w, o3l, o3f[5], o3s, o3sOwn;
    bool o3FaultOn = false, o3FaultOff = false;
    const auto o3Same = [](const O3Run& a, const O3Run& b) {
        return !a.fc.empty() && a.fc == b.fc && a.fd == b.fd && a.gc == b.gc && a.gd == b.gd;
    };
    bool o3LowResSame = false, o3QueueOk = false;
    qvfr::mvrpass::TestLiveState o3a{}, o3b{};
    const char* o3Why = "not run";
    {
        ComPtr<ID3D11Texture2D> vt = Tex(kW, kH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET);
        if (vt) dev->CreateRenderTargetView(vt.Get(), nullptr, &g_fwdTVel);
        for (int i = 0; i < 32; ++i) g_vtFwdRender[i] = (void*)&FakeFinish;
        g_vtFwdRender[0x48 / 8] = (void*)&FwdRenderExecute;
        qvfr::mvrpass::SetForwardRenderVtable((uintptr_t)g_vtFwdRender);
        qvfr::mvrpass::SetForwardTransparent(1);  // mode 2: below
        qvfr::mvrpass::SetForwardTransparentLate(false);  // on: below
        auto run = [&](int half) {
            g_fwdTHalf = half;
            FakeTask t{g_vtFwdRender};
            if (!qvfr::mvrpass::BeforeTask((uint8_t*)&t, 0)) RunTask(t);
            qvfr::mvrpass::AfterTask((uint8_t*)&t);
            return qvfr::mvrpass::TestLiveGet();
        };
        o3a = run(2);
        o3LowResSame = Read(g_s.focus.color.Get()) == lC;
        o3b = run(1);
        o3Why = qvfr::mvrpass::TransparentFromOuterWhy(0);
        o3QueueOk = !o3Why && FocusQueueOk();
        o3QueueOk &= BlurCountOk();
        const std::vector<uint64_t> c3 = Read(g_s.focus.color.Get()), d3 = Read(g_s.focus.depth.Get()),
                                    g3 = Read(g_s.game.color.Get());
        for (size_t i = 0; i < c3.size() && i < lC.size(); ++i) {
            o3Zeros += c3[i] == 0 && lC[i] != 0;
            o3Changed += c3[i] != lC[i];
        }
        for (uint64_t v : g3) o3OuterZeros += v == 0;
        for (size_t i = 0; i < d3.size() && i < lD.size(); ++i) o3DepthOff += d3[i] != lD[i];
        // Mode 2: the live pass again from the same start, then CForwardRender without copies in (the copies as the
        // live pass left them) and, with objects that write no depth, without the depth's copies back and out: the same
        // targets as mode 1. A clear of focus's color clone in between brings its copy in back; objects that write
        // depth the depth's copies back and out.
        auto again = [&](int mode, bool clearBetween, int half = 1, int raise = 0) {
            qvfr::mvrpass::SetForwardTransparent(mode);
            Restore();
            qvfr::mvrpass::OnFrameStart(true);
            qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
            qvfr::mvrpass::TestForwardLive(g_vtPhase3);
            FakeTask t{g_vtPhase3};
            if (!qvfr::mvrpass::BeforeTask((uint8_t*)&t, 0)) RunTask(t);
            qvfr::mvrpass::AfterTask((uint8_t*)&t);
            const float between[4] = {0.1f, 0.2f, 0.3f, 1.0f};
            if (clearBetween) ctx->ClearRenderTargetView(g_s.focus.rtv.Get(), between);
            O3Run r;
            if (raise) qvfr::mvrpass::TestLiveFault(raise, false);  // in the end of outer's CForwardRender
            r.lv = run(half);
            r.fc = Read(g_s.focus.color.Get());
            r.fd = Read(g_s.focus.depth.Get());
            r.gc = Read(g_s.game.color.Get());
            r.gd = Read(g_s.game.depth.Get());
            if (half > 1) {  // focus L's
                FakeTask f{g_vtFwdRender};
                const ComPtr<ID3D11RenderTargetView> outerVel = g_fwdTVel;
                ComPtr<ID3D11Texture2D> fv = Tex(kFW, kFH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET);
                g_fwdTVel.Reset();
                if (fv) dev->CreateRenderTargetView(fv.Get(), nullptr, &g_fwdTVel);
                qvfr::mvrpass::TestOriginal([](ID3D11Resource* x) -> ID3D11Resource* {
                    g_fwdTTailAsks += g_fwdTTailOn;
                    return x;
                });
                qvfr::mvrpass::SetSizes(kW, kH, kW, kH, kFW, kFH);
                g_outerSet = &g_s.focus;
                if (!qvfr::mvrpass::BeforeTask((uint8_t*)&f, 2)) RunTask(f);
                qvfr::mvrpass::AfterTask((uint8_t*)&f);
                g_outerSet = nullptr;
                qvfr::mvrpass::SetSizes(0, 0, 0, 0, 0, 0);
                qvfr::mvrpass::TestOriginal(nullptr);
                g_fwdTVel = outerVel;
                r.lv = qvfr::mvrpass::TestLiveGet();
            }
            return r;
        };
        D3D11_DEPTH_STENCIL_DESC nw{};
        nw.DepthEnable = TRUE;
        nw.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        nw.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
        dev->CreateDepthStencilState(&nw, &g_fwdTNoWrite);
        o3m1 = again(1, false);
        o3m2 = again(2, false);
        o3m2c = again(2, true);
        // Soft sprites: focus's as its own CForwardRender draws them on the same forward pass.
        g_fwdTSprites = true;
        o3s = again(2, false);
        o3sOwn = again(0, false);
        g_fwdTStop = true;
        g_outerSet = &g_s.focus;
        FakeTask own{g_vtFwdRender};
        RunTask(own);
        g_outerSet = nullptr;
        g_fwdTSprites = g_fwdTStop = false;
        o3sOwn.fc = Read(g_s.focus.color.Get());
        g_fwdTNoWrite.Reset();
        o3m2w = again(2, false);
        o3m1w = again(1, false);
        // mvr_forward_transparent_late: a frame with low-resolution objects stays with O3 (without it: above), and the
        // draws of focus's CForwardRender are counted by target.
        qvfr::mvrpass::SetForwardTransparentLate(true);
        o3l = again(2, false, 2);
        qvfr::mvrpass::SetForwardTransparentLate(false);
        // A fault in the end of outer's CForwardRender: focus draws its own transparent objects in that frame, the live
        // forward pass stays on; after three only O3 is off.
        qvfr::mvrpass::TestLiveFault(0, true);
        for (int i = 0; i < 3; ++i) o3f[i] = again(2, false, 1, i == 1 ? 0 : 1);
        o3FaultOn = qvfr::mvrpass::GetForwardTransparent() == 2;
        o3f[3] = again(2, false, 1, 1);
        o3FaultOff = qvfr::mvrpass::GetForwardTransparent() == 0;
        qvfr::mvrpass::TestLiveFault(0, true);
        o3f[4] = again(2, false);
        qvfr::mvrpass::SetForwardTransparent(2);
        qvfr::mvrpass::SetForwardRenderVtable(0);
        g_fwdTVel.Reset();
    }
    bool o3FaultOk = o3FaultOn && o3FaultOff && o3Same(o3f[1], o3m2w) && o3Same(o3f[4], o3m2w);
    for (int i = 0; i < 5; ++i) {
        const bool fault = i != 1 && i != 4;
        o3FaultOk = o3FaultOk && o3f[i].lv.on && !o3f[i].lv.faults && !o3f[i].lv.faultOff && o3f[i].lv.ok == 1 &&
                    o3f[i].lv.transparentOk == (fault ? 0u : 1u);
    }
    int spritePx = 0, spriteOff = 0;  // pixels a sprite changed, of them other than focus's own
    for (size_t i = 0; i < o3s.fc.size() && i < o3sOwn.fc.size() && i < lC.size(); ++i) {
        spritePx += o3sOwn.fc[i] != lC[i];
        spriteOff += MaxHalfDiff(o3s.fc[i], o3sOwn.fc[i]) > 0.02f;
    }
    const bool o3SpriteOk = o3QueueOk && o3s.lv.transparentOk == 1 && spritePx > 300 && spriteOff * 50 < spritePx;
    const bool o3LateOk = o3l.lv.transparentOk == 1 && o3l.lv.focusFirst == 1 && o3l.lv.focusLate == 1 &&
                          o3l.lv.focusHalf == 2 && LateQueueOk();
    // Mode 3 (default): focus's velocity pass (an R16G16 target with the depth clone) gets the conservative copy.
    ComPtr<ID3D11Texture2D> velTex = Tex(kFW, kFH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET);
    ComPtr<ID3D11RenderTargetView> velRtv;
    if (velTex) dev->CreateRenderTargetView(velTex.Get(), nullptr, &velRtv);
    qvfr::mvrpass::FocusGroupIn(0);
    bool velOk = false, plainOk = false;
    if (velRtv) {
        ID3D11RenderTargetView* vr = velRtv.Get();
        ctx->OMSetRenderTargets(1, &vr, g_s.focus.dsv.Get());
        ComPtr<ID3D11DepthStencilView> got;
        ctx->OMGetRenderTargets(0, nullptr, &got);
        ComPtr<ID3D11Resource> gr;
        if (got) got->GetResource(&gr);
        velOk = gr && gr.Get() != (ID3D11Resource*)g_s.focus.depth.Get();
        ID3D11RenderTargetView* fr = g_s.focus.rtv.Get();  // another target with the same depth: as it is
        ctx->OMSetRenderTargets(1, &fr, g_s.focus.dsv.Get());
        got.Reset();
        gr.Reset();
        ctx->OMGetRenderTargets(0, nullptr, &got);
        if (got) got->GetResource(&gr);
        plainOk = gr.Get() == (ID3D11Resource*)g_s.focus.depth.Get();
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }
    // B11: the velocity pass's first draw (the linear depth, R32 at the target's size, in PS t0) gets the fill and
    // both draws are dropped; after a bind without the depth clone the next draw goes into the target (top left
    // quarter, the PS gives 0 there).
    int velQuarter = 0, velMarked = 0, velOther = 0;
    bool fillWhyOn = false, fillWhyDepth = false, fillWhySkip = false;
    if (velRtv) {
        g_fill = FillCall{};
        g_fill.rtv = velRtv.Get();
        qvfr::mvrpass::SetVelocityFill(&FakeFill);
        // O2 step 3 arms on this: null in mode 3 with the skip on, a reason after a live switch away from either.
        {
            const int depthMode = qvfr::mvrpass::GetForwardDepth();
            const bool skipOn = qvfr::mvrpass::GetVelocitySkip();
            fillWhyOn = qvfr::mvrpass::VelocityFillWhy() == nullptr;
            qvfr::mvrpass::SetForwardDepth(2);
            fillWhyDepth = qvfr::mvrpass::VelocityFillWhy() != nullptr;
            qvfr::mvrpass::SetForwardDepth(depthMode);
            qvfr::mvrpass::SetVelocitySkip(false);
            fillWhySkip = qvfr::mvrpass::VelocityFillWhy() != nullptr;
            qvfr::mvrpass::SetVelocitySkip(skipOn);
        }
        const float zero[4] = {0, 0, 0, 0};
        ctx->ClearRenderTargetView(velRtv.Get(), zero);
        ID3D11RenderTargetView* vr = velRtv.Get();
        ctx->OMSetRenderTargets(1, &vr, g_s.focus.dsv.Get());
        ID3D11ShaderResourceView* ld = g_s.focus.srv2.Get();
        ctx->PSSetShaderResources(0, 1, &ld);
        const D3D11_VIEWPORT vp{0, 0, (float)kFW, (float)kFH, 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->VSSetShader(g_s.vsOcc.Get(), nullptr, 0);
        ctx->PSSetShader(g_s.zero.Get(), nullptr, 0);
        ctx->OMSetDepthStencilState(nullptr, 0);
        ctx->RSSetState(g_s.rs.Get());
        ctx->Draw(4, 0);
        ctx->Draw(4, 0);
        ctx->OMSetRenderTargets(1, &vr, nullptr);
        ctx->Draw(4, 0);
        ID3D11ShaderResourceView* none = nullptr;
        ctx->PSSetShaderResources(0, 1, &none);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        qvfr::mvrpass::SetVelocityFill(nullptr);
        const std::vector<uint64_t> v = Read(velTex.Get());
        for (UINT y = 0; y < kFH && v.size() == (size_t)kFW * kFH; ++y)
            for (UINT x = 0; x < kFW; ++x) {
                const uint64_t p = v[(size_t)y * kFW + x];
                if (x < kFW / 2 && y < kFH / 2)
                    velQuarter += p == 0;
                else if (p == kVelMarkBits)
                    ++velMarked;
                else
                    ++velOther;
            }
    }
    FakeTask build{g_vtBuild3};
    const int finishBefore = g_finish;
    const bool buildSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&build, 2);
    if (buildSkip) (*(TaskFn**)&build)[0x38 / 8](&build);
    FakeTask focusL{g_vtPhase3};  // the same class as outer's
    const bool liveFocusSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&focusL, 2);
    if (liveFocusSkip) {
        (*(TaskFn**)&focusL)[0x38 / 8](&focusL);
    } else {
        focusL.vt = g_vtFocus;
        RunTask(focusL);
    }
    qvfr::mvrpass::AfterTask((uint8_t*)&focusL);
    const int finishes = g_finish - finishBefore;
    // B19: focus L's live track map, with its G-buffer and forward from outer (above): build and render skipped, outer's
    // drawn. Focus L's draws are checked until its CEndEye: a PS without the map counts nothing, the G-buffer PS (it reads
    // the map) stops the skip, a draw after CEndEye is not checked. Focus R before (no forward from outer for eye R here)
    // and focus L after the stop draw theirs; the setting turned on again resumes it.
    for (int i = 0; i < 32; ++i) g_vtLtRender[i] = g_vtLtBuild[i] = (void*)&FakeFinish;
    qvfr::mvrpass::SetLiveTrackVtables((uintptr_t)g_vtLtRender, (uintptr_t)g_vtLtBuild);
    qvfr::mvrpass::SetLiveTrackSkip(true);
    qvfr::mvrpass::SetLiveTrackMvr(false);  // outer's render here only finishes (its MVR pass: below)
    const qvfr::mvrpass::TestLiveTrackState lt0 = qvfr::mvrpass::TestLiveTrackGet();
    FakeTask ltOuter{g_vtLtRender}, ltBuild{g_vtLtBuild}, ltRender{g_vtLtRender}, ltRenderR{g_vtLtRender},
        ltAgain{g_vtLtBuild};
    const bool ltOuterSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&ltOuter, 0);
    qvfr::mvrpass::TestEarlyMark(1);  // focus R: its G-buffer, SSAO and lights from outer, but no forward
    qvfr::mvrpass::FocusGroupIn(1);
    const bool ltRSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&ltRenderR, 3);
    const qvfr::mvrpass::TestLiveTrackState ltR = qvfr::mvrpass::TestLiveTrackGet();
    qvfr::mvrpass::EyeGroupEnd();
    qvfr::mvrpass::FocusGroupIn(0);
    const bool ltBuildSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&ltBuild, 2);
    const bool ltRenderSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&ltRender, 2);
    DrawForward(g_s.focus);
    const qvfr::mvrpass::TestLiveTrackState ltA = qvfr::mvrpass::TestLiveTrackGet();
    DrawGbuf(g_s.focus);
    const qvfr::mvrpass::TestLiveTrackState ltB = qvfr::mvrpass::TestLiveTrackGet();
    qvfr::mvrpass::EyeGroupEnd();
    DrawGbuf(g_s.focus);
    const qvfr::mvrpass::TestLiveTrackState ltC = qvfr::mvrpass::TestLiveTrackGet();
    // Stopped: the next build runs (the render of this frame stays skipped: its build was).
    const bool ltAgainSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&ltAgain, 2);
    const qvfr::mvrpass::TestLiveTrackState ltD = qvfr::mvrpass::TestLiveTrackGet();
    qvfr::mvrpass::SetLiveTrackSkip(true);
    const bool ltResumed = !qvfr::mvrpass::TestLiveTrackGet().stopped;
    qvfr::mvrpass::SetLiveTrackVtables(0, 0);
    const bool ltOk = !ltOuterSkip && ltBuildSkip && ltRenderSkip && ltA.skipped[0] == lt0.skipped[0] + 1 &&
                      ltA.builds[0] == lt0.builds[0] + 1 && ltA.checked > lt0.checked && ltA.reads == lt0.reads &&
                      !ltA.stopped && ltB.reads == lt0.reads + 1 && ltB.checked == ltA.checked + 1 && ltB.stopped &&
                      ltC.checked == ltB.checked && ltC.reads == ltB.reads && !ltRSkip &&
                      ltR.ran[1] == lt0.ran[1] + 1 && ltR.why.find("forward") != std::string::npos &&
                      ltR.skipped[0] == lt0.skipped[0] && !ltAgainSkip && ltD.builds[0] == ltA.builds[0] && ltResumed;
    // The focus clones the pass wrote (color, depth, the 1/2 size target and its depth) are noted for focus R's twins
    // (the twins themselves: qvfr_proxy_smoke --clones).
    const qvfr::mvrpass::TestLiveState lv = qvfr::mvrpass::TestLiveGet();
    qvfr::mvrpass::TestEnd();
    // mvr_livetrack_mvr: outer's CLiveTrackRender (here the forward grid into the game's set) draws focus's map as view
    // 1: its color corner goes into focus's clone as the live forward pass above wrote it, focus's depth clone stays as
    // it was, outer's targets as before, and the eye's early map run is skipped. With DLSS SR the pass does not start
    // (the early run draws focus's map).
    Restore();
    for (void*& p : g_vtLtOuter) p = (void*)&FakeFinish;
    g_vtLtOuter[0x48 / 8] = (void*)&OuterExecute;
    qvfr::mvrpass::SetLiveTrackVtables((uintptr_t)g_vtLtOuter, (uintptr_t)g_vtLtBuild);
    qvfr::mvrpass::SetSizes(kW, kH, kW, kH, kFW, kFH);
    qvfr::mvrpass::SetLiveTrackMvr(true);
    qvfr::mvrpass::OnFrameStart(true);
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    qvfr::mvrpass::TestForwardLive(g_vtPhase3);
    const qvfr::mvrpass::TestLtState ltm0 = qvfr::mvrpass::TestLtGet();
    FakeTask ltPass{g_vtLtOuter};
    const bool ltPassSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&ltPass, 0);
    if (!ltPassSkip) RunTask(ltPass);
    qvfr::mvrpass::AfterTask((uint8_t*)&ltPass);
    const qvfr::mvrpass::TestLtState ltm = qvfr::mvrpass::TestLtGet();
    const bool ltEarlySkipped = !qvfr::mvrpass::EarlyMapWanted(0);
    const std::vector<uint64_t> mgC = Read(g_s.game.color.Get()), mgD = Read(g_s.game.depth.Get());
    const std::vector<uint64_t> mC = Read(g_s.focus.color.Get()), mD = Read(g_s.focus.depth.Get());
    const std::vector<uint64_t> ltStartFD = Read(g_s.init[3].Get());
    qvfr::mvrpass::TestEnd();
    // The same with focus's map at the game's size (clones_lt_full): view 1 fills slice 1 and all of it goes into the
    // game-size clone, which the grid covers in the same share as the corner above (the same focus window and occluder),
    // also outside the corner; its depth stays, outer's targets as before.
    Restore();
    const bool ltFullMade = MakeFullStart();
    const std::vector<uint64_t> fStart = ltFullMade ? Read(g_ltFull.color.Get()) : std::vector<uint64_t>{};
    const std::vector<uint64_t> fStartD = ltFullMade ? Read(g_ltFull.depth.Get()) : std::vector<uint64_t>{};
    g_ltFullOn = ltFullMade;
    qvfr::mvrpass::OnFrameStart(true);
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    qvfr::mvrpass::TestForwardLive(g_vtPhase3);
    FakeTask ltFull{g_vtLtOuter};
    const bool ltFullSkip = qvfr::mvrpass::BeforeTask((uint8_t*)&ltFull, 0);
    if (!ltFullSkip) RunTask(ltFull);
    qvfr::mvrpass::AfterTask((uint8_t*)&ltFull);
    const qvfr::mvrpass::TestLtState ltf = qvfr::mvrpass::TestLtGet();
    const bool ltFullEarlySkipped = !qvfr::mvrpass::EarlyMapWanted(0);
    const std::vector<uint64_t> fC = ltFullMade ? Read(g_ltFull.color.Get()) : std::vector<uint64_t>{};
    const std::vector<uint64_t> fD = ltFullMade ? Read(g_ltFull.depth.Get()) : std::vector<uint64_t>{};
    const std::vector<uint64_t> fgC = Read(g_s.game.color.Get()), fgD = Read(g_s.game.depth.Get());
    g_ltFullOn = false;
    qvfr::mvrpass::TestEnd();
    double ltShareCorner = 0, ltShareFull = 0;
    size_t ltOutside = 0;
    {
        const std::vector<uint64_t> cStart = Read(g_s.init[2].Get());
        size_t n = 0;
        for (size_t i = 0; i < mC.size() && i < cStart.size(); ++i) n += mC[i] != cStart[i];
        ltShareCorner = mC.empty() ? 0 : (double)n / mC.size();
        n = 0;
        for (size_t i = 0; i < fC.size() && i < fStart.size(); ++i)
            if (fC[i] != fStart[i]) {
                ++n;
                ltOutside += (i % kW) >= kFW || (i / kW) >= kFH;
            }
        ltShareFull = fC.empty() ? 0 : (double)n / fC.size();
    }
    const bool ltFullOk = ltFullMade && !ltFullSkip && ltf.ok == ltm.ok + 1 && ltf.copiedBack == 2 && ltf.draws == 2 &&
                          fgC == lgC && fgD == lgD && fD == fStartD && ltFullEarlySkipped && ltOutside > 0 &&
                          ltShareCorner > 0.05 && std::fabs(ltShareFull - ltShareCorner) < 0.05;
    // A draw that reads a target of the pass: the MVR part ends before it, outer's targets come out as without MVR (bit
    // for bit) and the early run draws focus's map.
    bool selfMade = true;
    if (!g_self.b) {
        g_self.b = Tex(kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        g_self.bFocus = Tex(kFW, kFH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        g_self.bFull = Tex(kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        selfMade = g_self.b && g_self.bFocus && g_self.bFull &&
                   SUCCEEDED(dev->CreateRenderTargetView(g_self.b.Get(), nullptr, &g_self.bRtv)) &&
                   SUCCEEDED(dev->CreateRenderTargetView(g_self.bFull.Get(), nullptr, &g_self.bFullRtv)) &&
                   SUCCEEDED(dev->CreateShaderResourceView(g_s.game.color.Get(), nullptr, &g_self.aSrv));
    }
    g_vtLtOuter[0x48 / 8] = (void*)&SelfReadExecute;
    auto selfRun = [&](int mode, std::vector<uint64_t>& a, std::vector<uint64_t>& b, bool& early) {
        Restore();
        const float zero[4] = {0, 0, 0, 0};
        g_s.ctx->ClearRenderTargetView(g_self.bRtv.Get(), zero);
        if (g_ltFullOn) {
            MakeFullStart();
            g_s.ctx->ClearRenderTargetView(g_self.bFullRtv.Get(), zero);
        }
        qvfr::mvrpass::SetLiveTrackMvr(mode);
        qvfr::mvrpass::OnFrameStart(true);
        qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
        qvfr::mvrpass::TestForwardLive(g_vtPhase3);
        FakeTask t{g_vtLtOuter};
        if (!qvfr::mvrpass::BeforeTask((uint8_t*)&t, 0)) RunTask(t);
        qvfr::mvrpass::AfterTask((uint8_t*)&t);
        early = qvfr::mvrpass::EarlyMapWanted(0);
        a = Read(g_s.game.color.Get());
        b = Read(g_self.b.Get());
        qvfr::mvrpass::TestEnd();
    };
    std::vector<uint64_t> selfA, selfB, plainA, plainB;
    bool selfEarly = false, plainEarly = false;
    if (selfMade) {
        selfRun(1, selfA, selfB, selfEarly);
        const qvfr::mvrpass::TestLtState sr = qvfr::mvrpass::TestLtGet();
        selfRun(0, plainA, plainB, plainEarly);
        selfMade = sr.passes == ltf.passes + 1 && sr.ok == ltf.ok;
        selfMade = selfMade && sr.why.find("reads a target of the pass") != std::string::npos;
    }
    // With focus's map at the game's size the draw runs once more on focus's map: the pass is done (the early run
    // skipped), outer's targets as without MVR, focus's A as in the full run above and its B the same draw on that A.
    std::vector<uint64_t> fsA, fsB, fsFA, fsFB, fsRef;
    bool fsEarly = true, fsMade = selfMade && ltFullMade, fsCmpOk = false;
    qvfr::mvrpass::TestLtState fsState{};
    // The full run asks for its targets (the color, the depth, the second target) as three-slice arrays.
    static std::vector<std::pair<ID3D11Resource*, UINT>> s_ltWant;
    s_ltWant.clear();
    if (fsMade) {
        g_ltFullOn = true;
        qvfr::mvrpass::TestNative(nullptr, [](ID3D11Resource* r, UINT slices, bool) { s_ltWant.push_back({r, slices}); });
        selfRun(1, fsA, fsB, fsEarly);
        qvfr::mvrpass::TestNative(nullptr, nullptr);
        fsState = qvfr::mvrpass::TestLtGet();
        fsFA = Read(g_ltFull.color.Get());
        fsFB = Read(g_self.bFull.Get());
        g_ltFullOn = false;
        // The reference: the second draw by hand on focus's A, after DrawForward's state.
        ComPtr<ID3D11Texture2D> ref =
            Tex(kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        ComPtr<ID3D11RenderTargetView> refRtv;
        ComPtr<ID3D11ShaderResourceView> fullASrv;
        fsMade = ref && SUCCEEDED(dev->CreateRenderTargetView(ref.Get(), nullptr, &refRtv)) &&
                 SUCCEEDED(dev->CreateShaderResourceView(g_ltFull.color.Get(), nullptr, &fullASrv));
        if (fsMade) {
            Restore();
            const float zero[4] = {0, 0, 0, 0};
            g_s.ctx->ClearRenderTargetView(refRtv.Get(), zero);
            DrawForward(g_s.game);
            SelfReadSecond(refRtv.Get(), fullASrv.Get());
            fsRef = Read(ref.Get());
        }
        // Mode 2: the same into the comparison's textures, focus's map left to the early run.
        std::vector<uint64_t> a2, b2;
        bool early2 = false;
        g_ltFullOn = true;
        selfRun(2, a2, b2, early2);
        const std::vector<uint64_t> b2Focus = Read(g_self.bFull.Get());
        g_ltFullOn = false;
        const qvfr::mvrpass::TestLtState s2 = qvfr::mvrpass::TestLtGet();
        fsCmpOk = s2.ok == fsState.ok + 1 && early2 && b2Focus == std::vector<uint64_t>(fsFB.size(), 0) && a2 == fsA &&
                  b2 == fsB;
    }
    // The same on the game's three-slice arrays (as the clones module makes them for the requests above): each target
    // is its own focus clone, slice 1 focus L's and 2 focus R's. Outer L's pass, then outer R's in the same frame (the
    // same window): slice 0 as outer's pass without MVR, slices 1 and 2 as focus's map of the full run (both targets),
    // nothing copied in, back or into focus's map, both early runs skipped.
    auto wanted3 = [&](ID3D11Resource* r) {
        for (const auto& w : s_ltWant)
            if (w.first == r && w.second == 3) return true;
        return false;
    };
    const bool ltWantOk = fsMade && wanted3(g_s.game.color.Get()) && wanted3(g_s.game.depth.Get()) &&
                          wanted3(g_self.b.Get());
    static ID3D11Resource* s_ltArr[3] = {};
    qvfr::mvrpass::TestLtState slState[2]{};
    bool slEarly[2] = {true, true}, slMade = fsMade;
    std::vector<uint64_t> slA[3], slB[3];
    if (slMade) {
        D3D11_TEXTURE2D_DESC cd{}, dd{};
        g_s.game.color->GetDesc(&cd);
        g_s.game.depth->GetDesc(&dd);
        cd.ArraySize = dd.ArraySize = 3;
        cd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        dd.BindFlags |= D3D11_BIND_SHADER_RESOURCE;  // as the clones module makes a typeless depth's array
        ComPtr<ID3D11Texture2D> aArr, dArr, bArr;
        ComPtr<ID3D11RenderTargetView> aRtv, bRtv;
        ComPtr<ID3D11DepthStencilView> dDsv;
        ComPtr<ID3D11ShaderResourceView> aSrv;
        D3D11_RENDER_TARGET_VIEW_DESC rv{};  // views like the engine's: they see slice 0
        rv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT;
        dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D = {0, 1};
        slMade = SUCCEEDED(dev->CreateTexture2D(&cd, nullptr, &aArr)) &&
                 SUCCEEDED(dev->CreateTexture2D(&dd, nullptr, &dArr)) &&
                 SUCCEEDED(dev->CreateTexture2D(&cd, nullptr, &bArr)) &&
                 SUCCEEDED(dev->CreateRenderTargetView(aArr.Get(), &rv, &aRtv)) &&
                 SUCCEEDED(dev->CreateRenderTargetView(bArr.Get(), &rv, &bRtv)) &&
                 SUCCEEDED(dev->CreateDepthStencilView(dArr.Get(), &dv, &dDsv)) &&
                 SUCCEEDED(dev->CreateShaderResourceView(aArr.Get(), &sv, &aSrv));
        if (slMade) {
            // Slice 0: outer's start; slices 1 and 2: focus's map's start at the game's size; the second target zero.
            Restore();
            MakeFullStart();
            const float zero[4] = {0, 0, 0, 0};
            ctx->ClearRenderTargetView(g_self.bFullRtv.Get(), zero);
            ComPtr<ID3D11Texture2D> bZero =
                Tex(kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
            ctx->CopyResource(bZero.Get(), g_self.bFull.Get());
            auto outerStart = [&] {
                ctx->CopySubresourceRegion(aArr.Get(), 0, 0, 0, 0, g_s.init[0].Get(), 0, nullptr);
                ctx->CopySubresourceRegion(dArr.Get(), 0, 0, 0, 0, g_s.init[1].Get(), 0, nullptr);
                ctx->CopySubresourceRegion(bArr.Get(), 0, 0, 0, 0, bZero.Get(), 0, nullptr);
            };
            outerStart();
            for (UINT s = 1; s < 3; ++s) {
                ctx->CopySubresourceRegion(aArr.Get(), s, 0, 0, 0, g_ltFull.color.Get(), 0, nullptr);
                ctx->CopySubresourceRegion(dArr.Get(), s, 0, 0, 0, g_ltFull.depth.Get(), 0, nullptr);
                ctx->CopySubresourceRegion(bArr.Get(), s, 0, 0, 0, bZero.Get(), 0, nullptr);
            }
            Set plain = g_s.game;
            const SelfRead plainSelf = g_self;
            g_s.game.color = aArr;
            g_s.game.rtv = aRtv;
            g_s.game.depth = dArr;
            g_s.game.dsv = dDsv;
            g_self.b = bArr;
            g_self.bRtv = bRtv;
            g_self.aSrv = aSrv;
            s_ltArr[0] = aArr.Get();
            s_ltArr[1] = dArr.Get();
            s_ltArr[2] = bArr.Get();
            g_ltSlicesOn = true;
            qvfr::mvrpass::TestNative(
                [](ID3D11Resource* r) { return r && (r == s_ltArr[0] || r == s_ltArr[1] || r == s_ltArr[2]); }, nullptr,
                [](ID3D11Resource* o, int eye, uint32_t* w, uint32_t* h) -> int {
                    if (!o || (o != s_ltArr[0] && o != s_ltArr[1] && o != s_ltArr[2])) return 0;
                    if (w) *w = kW;
                    if (h) *h = kH;
                    return eye == 1 ? 2 : 1;
                });
            qvfr::mvrpass::SetLiveTrackMvr(1);
            qvfr::mvrpass::OnFrameStart(true);
            qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
            qvfr::mvrpass::SetWindow(1, true, sx, ox, sy, oy, kW, kH);
            qvfr::mvrpass::TestForwardLive(g_vtPhase3);
            for (int eye = 0; eye < 2; ++eye) {
                if (eye == 1) outerStart();  // outer R starts from what its earlier tasks left in slice 0
                FakeTask t{g_vtLtOuter};
                if (!qvfr::mvrpass::BeforeTask((uint8_t*)&t, eye)) RunTask(t);
                qvfr::mvrpass::AfterTask((uint8_t*)&t);
                slState[eye] = qvfr::mvrpass::TestLtGet();
                slEarly[eye] = qvfr::mvrpass::EarlyMapWanted(eye);
            }
            for (UINT s = 0; s < 3; ++s) {
                slA[s] = Read(aArr.Get(), s);
                slB[s] = Read(bArr.Get(), s);
            }
            qvfr::mvrpass::TestEnd();
            qvfr::mvrpass::TestNative(nullptr, nullptr);
            g_ltSlicesOn = false;
            g_s.game = plain;
            g_self = plainSelf;
        }
    }
    const qvfr::mvrpass::TestLtState& sl0 = slState[0];
    const qvfr::mvrpass::TestLtState& sl1 = slState[1];
    const bool ltSlicesOk = ltWantOk && slMade && sl0.ok == fsState.ok + 2 && sl1.ok == sl0.ok + 1 &&
                            sl0.sliceTargets == 3 && sl1.sliceTargets == 3 && sl0.copiedBack == 0 &&
                            sl1.copiedBack == 0 && sl0.copyIns == 0 && sl1.copyIns == 0 && !slEarly[0] && !slEarly[1] &&
                            slA[0] == plainA && slB[0] == plainB && slA[1] == fsFA && slB[1] == fsFB && slA[2] == fsFA &&
                            slB[2] == fsFB;
    qvfr::mvrpass::SetLiveTrackMvr(1);
    g_vtLtOuter[0x48 / 8] = (void*)&OuterExecute;
    const qvfr::mvrpass::TestLtState ltSelf = qvfr::mvrpass::TestLtGet();
    const bool ltSelfOk = selfMade && selfEarly && selfA == plainA && selfB == plainB && !selfA.empty() &&
                          selfB != std::vector<uint64_t>(selfB.size(), 0);
    const bool ltSelfFullOk = fsMade && fsState.ok == ltf.ok + 1 && !fsEarly && fsA == plainA && fsB == plainB &&
                              fsFA == fC && fsFB == fsRef && fsFB != std::vector<uint64_t>(fsFB.size(), 0) && fsCmpOk;
    // Mode 2 (diagnosis): the pass runs into its scratch textures, focus's clone keeps what it had and the early run
    // still goes.
    Restore();
    qvfr::mvrpass::SetLiveTrackMvr(2);
    qvfr::mvrpass::OnFrameStart(true);
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    qvfr::mvrpass::TestForwardLive(g_vtPhase3);
    FakeTask ltCmp{g_vtLtOuter};
    if (!qvfr::mvrpass::BeforeTask((uint8_t*)&ltCmp, 0)) RunTask(ltCmp);
    qvfr::mvrpass::AfterTask((uint8_t*)&ltCmp);
    const qvfr::mvrpass::TestLtState ltCmpState = qvfr::mvrpass::TestLtGet();
    const bool ltCmpEarly = qvfr::mvrpass::EarlyMapWanted(0);
    const bool ltCmpClone = Read(g_s.focus.color.Get()) == Read(g_s.init[2].Get());
    qvfr::mvrpass::SetLiveTrackMvr(1);
    qvfr::mvrpass::TestEnd();
    Restore();
    qvfr::mvrpass::SetSceneSizes(kW / 2, kH / 2, kFW / 2, kFH / 2);
    qvfr::mvrpass::SetSrActive(true);
    qvfr::mvrpass::OnFrameStart(true);
    qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
    qvfr::mvrpass::TestForwardLive(g_vtPhase3);
    FakeTask ltSr{g_vtLtOuter};
    if (!qvfr::mvrpass::BeforeTask((uint8_t*)&ltSr, 0)) RunTask(ltSr);
    qvfr::mvrpass::AfterTask((uint8_t*)&ltSr);
    const qvfr::mvrpass::TestLtState ltSrState = qvfr::mvrpass::TestLtGet();
    const bool ltSrEarly = qvfr::mvrpass::EarlyMapWanted(0);
    qvfr::mvrpass::SetSrActive(false);
    qvfr::mvrpass::SetSceneSizes(0, 0, 0, 0);
    qvfr::mvrpass::SetSizes(0, 0, 0, 0, 0, 0);
    qvfr::mvrpass::SetLiveTrackVtables(0, 0);
    qvfr::mvrpass::TestEnd();
    const bool ltMvrOk = !ltPassSkip && ltm.passes == ltm0.passes + 1 && ltm.ok == ltm0.ok + 1 && ltm.draws == 2 &&
                         ltm.copiedBack == 2 && mC == lC && mgC == lgC && mgD == lgD && mD == ltStartFD &&
                         ltEarlySkipped && ltCmpState.passes == ltSelf.passes + 1 && ltCmpState.ok == ltSelf.ok + 1 &&
                         ltCmpEarly && ltCmpClone && ltSrState.passes == ltCmpState.passes && ltSrEarly && ltFullOk &&
                         ltSelfOk && ltSelfFullOk && ltSlicesOk;
    // B17: the same live pass with outer's depth as the game's own two-slice array (the G-buffer's depth, which the
    // clones module makes one in the game; the color stays a single texture): no copy of the depth's slice 0 in or back,
    // outer's color and depth (slice 0) and focus's clones as in the live run above, bit for bit.
    ComPtr<ID3D11Texture2D> arrDepth;
    ComPtr<ID3D11DepthStencilView> arrDsv;
    {
        D3D11_TEXTURE2D_DESC ad{};
        g_s.game.depth->GetDesc(&ad);
        ad.ArraySize = 2;
        ad.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
        D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT;
        dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        if (SUCCEEDED(dev->CreateTexture2D(&ad, nullptr, &arrDepth))) dev->CreateDepthStencilView(arrDepth.Get(), &dv, &arrDsv);
    }
    static ID3D11Resource* s_arrDepth = nullptr;
    s_arrDepth = arrDepth.Get();
    qvfr::mvrpass::TestLiveState nlv{};
    std::vector<uint64_t> ngC, ngD, nC, nD;
    if (arrDsv) {
        Restore();
        ctx->CopySubresourceRegion(arrDepth.Get(), 0, 0, 0, 0, g_s.init[1].Get(), 0, nullptr);
        const ComPtr<ID3D11Texture2D> plainDepth = g_s.game.depth;
        const ComPtr<ID3D11DepthStencilView> plainDsv = g_s.game.dsv;
        g_s.game.depth = arrDepth;
        g_s.game.dsv = arrDsv;
        qvfr::mvrpass::TestNative([](ID3D11Resource* r) { return r && r == s_arrDepth; }, nullptr);
        qvfr::mvrpass::SetForward(true);
        qvfr::mvrpass::OnFrameStart(true);
        qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
        qvfr::mvrpass::TestForwardLive(g_vtPhase3);
        FakeTask outerN{g_vtPhase3};
        if (!qvfr::mvrpass::BeforeTask((uint8_t*)&outerN, 0)) RunTask(outerN);
        qvfr::mvrpass::AfterTask((uint8_t*)&outerN);
        nlv = qvfr::mvrpass::TestLiveGet();
        ngC = Read(g_s.game.color.Get());
        ngD = Read(arrDepth.Get(), 0);
        nC = Read(g_s.focus.color.Get());
        nD = Read(g_s.focus.depth.Get());
        qvfr::mvrpass::TestEnd();
        qvfr::mvrpass::TestNative(nullptr, nullptr);
        g_s.game.depth = plainDepth;
        g_s.game.dsv = plainDsv;
    }
    // The same with the depth as an array of four slices (the four views' G-buffer, mvr_pass.h SetFourViews): the pass
    // draws into slices 0 and 1 as before, slices 2 and 3 (another pass's images) stay as they are.
    bool fourSlicesOk = false;
    {
        ComPtr<ID3D11Texture2D> four;
        ComPtr<ID3D11DepthStencilView> fourDsv, rest;
        D3D11_TEXTURE2D_DESC ad{};
        g_s.game.depth->GetDesc(&ad);
        ad.ArraySize = 4;
        ad.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
        const CD3D11_DEPTH_STENCIL_VIEW_DESC dv(D3D11_DSV_DIMENSION_TEXTURE2D, DXGI_FORMAT_D32_FLOAT);
        const CD3D11_DEPTH_STENCIL_VIEW_DESC rv(D3D11_DSV_DIMENSION_TEXTURE2DARRAY, DXGI_FORMAT_D32_FLOAT, 0, 2, 2);
        if (SUCCEEDED(dev->CreateTexture2D(&ad, nullptr, &four)) && SUCCEEDED(dev->CreateDepthStencilView(four.Get(), &dv, &fourDsv)) &&
            SUCCEEDED(dev->CreateDepthStencilView(four.Get(), &rv, &rest))) {
            Restore();
            ctx->CopySubresourceRegion(four.Get(), 0, 0, 0, 0, g_s.init[1].Get(), 0, nullptr);
            ctx->ClearDepthStencilView(rest.Get(), D3D11_CLEAR_DEPTH, 0.125f, 0);
            const std::vector<uint64_t> before = Read(four.Get(), 2);
            const ComPtr<ID3D11Texture2D> plainDepth = g_s.game.depth;
            const ComPtr<ID3D11DepthStencilView> plainDsv = g_s.game.dsv;
            g_s.game.depth = four;
            g_s.game.dsv = fourDsv;
            s_arrDepth = four.Get();
            const auto isArr = [](ID3D11Resource* r) { return r && r == s_arrDepth; };
            qvfr::mvrpass::TestNative(isArr, nullptr);
            qvfr::mvrpass::TestFour(nullptr, isArr);
            qvfr::mvrpass::OnFrameStart(true);
            qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
            qvfr::mvrpass::TestForwardLive(g_vtPhase3);
            FakeTask outerN{g_vtPhase3};
            if (!qvfr::mvrpass::BeforeTask((uint8_t*)&outerN, 0)) RunTask(outerN);
            qvfr::mvrpass::AfterTask((uint8_t*)&outerN);
            const qvfr::mvrpass::TestLiveState v = qvfr::mvrpass::TestLiveGet();
            fourSlicesOk = v.ok == 1 && v.native == 1 && Read(g_s.game.color.Get()) == ngC && Read(four.Get(), 0) == ngD &&
                           Read(g_s.focus.color.Get()) == nC && Read(g_s.focus.depth.Get()) == nD && !ngC.empty() &&
                           Read(four.Get(), 2) == before && Read(four.Get(), 3) == before;
            qvfr::mvrpass::TestEnd();
            qvfr::mvrpass::TestNative(nullptr, nullptr);
            qvfr::mvrpass::TestFour(nullptr, nullptr);
            g_s.game.depth = plainDepth;
            g_s.game.dsv = plainDsv;
        }
    }
    // The live pass with a draw into the 1/2 size target by a PS without screen inputs (the game's clouds in
    // multiplayer): with mvr_forward_other view 1 draws it into the copy's slice 1 at the clone's share (32 x 24 of
    // 48 x 40), which goes into focus's 1/2 size clones; without it the pass falls back to focus's own.
    const qvfr::mvrps::Info halfInfo = qvfr::mvrps::InfoOf(g_s.half.Get());
    // Then focus L's G-buffer task (mvr_gbuffer_with_forward): skipped after the pass from outer, drawn by the group
    // after the fallen-back pass (its forward geometry would not match outer's G-buffer).
    struct HalfRun {
        qvfr::mvrpass::TestLiveState lv;
        std::vector<uint64_t> gC, fC, gH, gHD, fH, fHD;
        bool gbufSkipped = false;
    };
    auto runHalf = [&](bool on) {
        HalfRun r;
        Restore();
        ctx->ClearRenderTargetView(g_s.focus.halfRtv.Get(), mark);
        ctx->ClearDepthStencilView(g_s.focus.halfDsv.Get(), D3D11_CLEAR_DEPTH, 0.25f, 0);
        ctx->ClearRenderTargetView(g_s.game.fullRtv.Get(), mark);
        ctx->ClearRenderTargetView(g_s.focus.fullRtv.Get(), mark);
        qvfr::mvrpass::TestSetForwardOther(on);
        g_halfDraw = true;
        g_halfPs = g_s.half.Get();
        qvfr::mvrpass::OnFrameStart(true);
        qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
        qvfr::mvrpass::TestForwardLive(g_vtPhase3);
        FakeTask t{g_vtPhase3};
        if (!qvfr::mvrpass::BeforeTask((uint8_t*)&t, 0)) RunTask(t);
        qvfr::mvrpass::AfterTask((uint8_t*)&t);
        r.lv = qvfr::mvrpass::TestLiveGet();
        r.gC = Read(g_s.game.color.Get());
        r.fC = Read(g_s.focus.color.Get());
        r.gH = Read(g_s.game.half.Get());
        r.gHD = Read(g_s.game.halfDepth.Get());
        r.fH = Read(g_s.focus.half.Get());
        r.fHD = Read(g_s.focus.halfDepth.Get());
        FakeTask g1{g_vtPhase1};
        r.gbufSkipped = qvfr::mvrpass::BeforeTask((uint8_t*)&g1, 2);
        qvfr::mvrpass::AfterTask((uint8_t*)&g1);
        qvfr::mvrpass::TestEnd();
        g_halfDraw = false;
        g_halfPs = nullptr;
        qvfr::mvrpass::TestSetForwardOther(true);
        return r;
    };
    const HalfRun hOn = runHalf(true), hOff = runHalf(false);
    // Both views read the 1/2 size target they drew; an unknown shader gets outer's and fails the pass (focus draws its
    // own).
    g_overPs = g_s.over.Get();
    const HalfRun oOn = runHalf(true);
    g_overPs = g_s.over2.Get();
    const HalfRun oOther = runHalf(true);
    g_overFull = true;
    g_overPs = g_s.over.Get();
    const HalfRun oFull = runHalf(true);
    g_overFull = false;
    g_overPs = nullptr;
    auto differ = [](const std::vector<uint64_t>& a, const std::vector<uint64_t>& b) {
        if (a.empty() || a.size() != b.size()) return 1 << 30;
        int d = 0;
        for (size_t i = 0; i < a.size(); ++i) d += a[i] != b[i];
        return d;
    };
    const int hpx = (int)((kFW / 2) * (kFH / 2));
    int hCovered = 0, hCBig = 0, hDOff = 0;
    float hMax = 0;
    for (size_t i = 0; i < hOn.fH.size() && i < refFHalf.size() && i < hOn.fHD.size() && i < refFHalfD.size(); ++i) {
        hCovered += refFHalf[i] != 0;
        const float d = MaxHalfDiff(hOn.fH[i], refFHalf[i]);
        hCBig += d > 0.02f;
        hMax = std::max(hMax, d);
        hDOff += std::fabs(AsFloat(hOn.fHD[i]) - AsFloat(refFHalfD[i])) > 1e-5f;
    }
    const int hOuter = differ(hOn.gH, refHalf) + differ(hOn.gHD, refHalfD), hColor = differ(hOn.gC, lgC);
    const bool halfOk = halfInfo.kind == qvfr::mvrps::Kind::NotNeeded && hOn.lv.passes == 1 && hOn.lv.ok == 1 &&
                        hOn.lv.otherDraws == 1 && hOn.lv.otherTargets == 2 && hOn.fH.size() == (size_t)hpx &&
                        hOuter == 0 && hColor == 0 && hCovered > hpx / 3 && hCBig * 100 <= hpx &&
                        hDOff * 100 <= hpx && hOff.lv.ok == 0 && hOff.lv.otherDraws == 0 &&
                        hOff.lv.why.find("mvr_forward_other off") != std::string::npos;
    const bool gbufFwdOk = hOn.gbufSkipped && !hOff.gbufSkipped;
    auto over = [](const std::vector<uint64_t>& a, const std::vector<uint64_t>& b, float tol) {
        if (a.empty() || a.size() != b.size()) return 1 << 30;
        int d = 0;
        for (size_t i = 0; i < a.size(); ++i) d += MaxHalfDiff(a[i], b[i]) > tol;
        return d;
    };
    const int oOuter = over(oOn.gC, refOver[0], 2.0f / 255), oFocus = over(oOn.fC, refFOver[0], 0.02f),
              oSeen = over(refOver[0], lgC, 0.02f), oFSeen = over(refFOver[0], refFC, 0.02f),
              oOuter2 = over(oOther.gC, refOver[1], 2.0f / 255);
    const int oFullO = over(oFull.gC, refFull, 2.0f / 255), oFullF = over(oFull.fC, refFFull, 0.02f);
    const bool fullOk = oFull.lv.ok == 1 && oFull.lv.composites == 1 && oFullO == 0 && oFullF * 100 <= (int)(kFW * kFH) &&
                        over(refFull, lgC, 0.02f) > (int)(kW * kH) / 4;
    printf("  the same from a target of the pass's size: ok %u (%s), such draws %u; outer %d px off, focus %d px off (%s)\n",
           oFull.lv.ok, oFull.lv.why.empty() ? "-" : oFull.lv.why.c_str(), oFull.lv.composites, oFullO, oFullF,
           fullOk ? "OK" : "WRONG");
    const bool overOk = fullOk && oOn.lv.passes == 1 && oOn.lv.ok == 1 && oOn.lv.composites == 1 && oOuter == 0 &&
                        oFocus * 100 <= (int)(kFW * kFH) && oSeen > (int)(kW * kH) / 4 &&
                        oFSeen > (int)(kFW * kFH) / 4 && oOther.lv.ok == 0 && oOuter2 == 0 &&
                        oOther.lv.why.find("reads a target of this pass") != std::string::npos;
    printf("  the 1/2 size target laid over the pass's own in the same pass (the game's clouds): passes %u, ok %u (%s), "
           "such draws %u; outer vs its own pass %d px by > 2/255 (%d px covered); focus vs its own pass %d px by > 0.02 "
           "(%d px covered); by another shader: ok %u (%s), outer %d px off (%s)\n",
           oOn.lv.passes, oOn.lv.ok, oOn.lv.why.empty() ? "-" : oOn.lv.why.c_str(), oOn.lv.composites, oOuter, oSeen,
           oFocus, oFSeen, oOther.lv.ok, oOther.lv.why.c_str(), oOuter2, overOk ? "OK" : "WRONG");
    // A fault in the end of the live pass, before the game's state is back: MVR stays on, focus L's CPhase3Render runs
    // in its own group in that frame, the next pass gives what the live run above gave (the game's state came back);
    // after three faults the live pass stays off (focus's own pass) until the count is reset.
    struct FaultRun {
        qvfr::mvrpass::TestLiveState lv;
        bool focusSkipped = false;
        std::vector<uint64_t> gC, gD, fC, fD;
    };
    auto runFault = [&](int raise) {
        FaultRun r;
        Restore();
        qvfr::mvrpass::TestLiveFault(raise, false);
        qvfr::mvrpass::OnFrameStart(true);
        qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
        qvfr::mvrpass::TestForwardLive(g_vtPhase3);
        FakeTask t{g_vtPhase3};
        if (!qvfr::mvrpass::BeforeTask((uint8_t*)&t, 0)) RunTask(t);
        qvfr::mvrpass::AfterTask((uint8_t*)&t);
        r.lv = qvfr::mvrpass::TestLiveGet();
        r.gC = Read(g_s.game.color.Get());
        r.gD = Read(g_s.game.depth.Get());
        r.fC = Read(g_s.focus.color.Get());
        r.fD = Read(g_s.focus.depth.Get());
        FakeTask f{g_vtPhase3};
        r.focusSkipped = qvfr::mvrpass::BeforeTask((uint8_t*)&f, 2);
        qvfr::mvrpass::AfterTask((uint8_t*)&f);
        qvfr::mvrpass::TestLiveFault(0, false);
        qvfr::mvrpass::TestEnd();
        return r;
    };
    qvfr::mvrpass::TestLiveFault(0, true);
    const FaultRun fl1 = runFault(1), fa1 = runFault(0), fl2 = runFault(1), fl3 = runFault(1), fa2 = runFault(0);
    qvfr::mvrpass::TestLiveFault(0, true);
    const FaultRun fa3 = runFault(0);
    // The texture mip bias of the live pass's draws.
    struct MipRun {
        std::vector<float> draws, tail;
        float before = 0, after = 0;
        uint64_t parts = 0;
        unsigned ok = 0, faults = 0, transparentOk = 0;
    };
    const bool mipMade = g_mip.Install(dev.Get());
    auto runMip = [&](bool live, int raise, float outer, float focus, bool o3 = false) {
        namespace smp = qvfr::samplers;
        MipRun r;
        const uint64_t parts0 = smp::TestSharedParts();
        Restore();
        g_mip.on = mipMade;
        g_mip.draws.clear();
        g_mip.tail.clear();
        qvfr::mvrpass::TestLiveFault(raise, true);
        qvfr::mvrpass::OnFrameStart(live);
        smp::SetViewBias(true, true, outer, focus);
        qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
        if (live) qvfr::mvrpass::TestForwardLive(g_vtPhase3);
        smp::BeginGroup(0, ctx.Get());
        g_mip.Bind(ctx.Get(), MipBiasProbe::kBefore);
        g_mip.Bind(ctx.Get(), MipBiasProbe::kInside);
        r.before = MipBiasProbe::Now(ctx.Get());
        FakeTask t{g_vtPhase3};
        if (!qvfr::mvrpass::BeforeTask((uint8_t*)&t, 0)) RunTask(t);
        qvfr::mvrpass::AfterTask((uint8_t*)&t);
        if (o3) {  // outer's CForwardRender after it
            FakeTask f{g_vtFwdRender};
            if (!qvfr::mvrpass::BeforeTask((uint8_t*)&f, 0)) RunTask(f);
            qvfr::mvrpass::AfterTask((uint8_t*)&f);
        }
        r.after = MipBiasProbe::Now(ctx.Get());
        smp::EndGroup();
        const qvfr::mvrpass::TestLiveState ms = qvfr::mvrpass::TestLiveGet();
        r.ok = ms.ok;
        r.faults = ms.faults;
        r.transparentOk = ms.transparentOk;
        r.draws = g_mip.draws;
        r.tail = g_mip.tail;
        r.parts = smp::TestSharedParts() - parts0;
        qvfr::mvrpass::TestLiveFault(0, true);
        qvfr::mvrpass::TestEnd();
        smp::SetViewBias(false, true, 0, 0);
        g_mip.on = false;
        return r;
    };
    const MipRun mipOn = runMip(true, 0, -2.0f, -1.0f), mipLive = runMip(true, 0, -1.5f, -0.5f),
                 mipLow = runMip(true, 0, -1.0f, -2.0f), mipFault = runMip(true, 1, -2.0f, -1.0f),
                 mipOff = runMip(false, 0, -2.0f, -1.0f);
    // O3's draws take the shared bias too, the rest of the task outer's.
    MipRun mipO3;
    {
        ComPtr<ID3D11Texture2D> vt = Tex(kW, kH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET);
        if (vt) dev->CreateRenderTargetView(vt.Get(), nullptr, &g_fwdTVel);
        qvfr::mvrpass::SetForwardRenderVtable((uintptr_t)g_vtFwdRender);
        const int half = g_fwdTHalf;
        g_fwdTHalf = 0;
        mipO3 = runMip(true, 0, -2.0f, -1.0f, true);
        g_fwdTHalf = half;
        qvfr::mvrpass::SetForwardRenderVtable(0);
        g_fwdTVel.Reset();
    }
    auto mipAs = [](const MipRun& r, float outer, float shared, uint64_t parts) {
        return r.before == outer && MipBiasProbe::All(r.draws, 2, shared) && r.after == outer && r.parts == parts;
    };
    const bool mipOk = mipMade && mipAs(mipOn, -2.0f, -1.0f, 1) && mipOn.ok == 1 && mipAs(mipLive, -1.5f, -0.5f, 1) &&
                       mipLive.ok == 1 && mipAs(mipFault, -2.0f, -1.0f, 1) && mipFault.ok == 0 && mipFault.faults == 1 &&
                       mipAs(mipLow, -1.0f, -1.0f, 1) && mipLow.ok == 1 &&
                       mipAs(mipOff, -2.0f, -2.0f, 0) && mipOff.ok == 0 && mipO3.transparentOk == 1 &&
                       mipO3.parts == 2 && MipBiasProbe::All(mipO3.draws, 3, -1.0f) &&
                       MipBiasProbe::All(mipO3.tail, 1, -2.0f) && mipO3.after == -2.0f;
    const int faultAfter = differ(fa1.gC, lgC) + differ(fa1.gD, lgD) + differ(fa1.fC, lC) + differ(fa1.fD, lD);
    const int faultReset = differ(fa3.gC, lgC) + differ(fa3.fC, lC);
    const bool faultOk = fl1.lv.on && fl1.lv.faults == 1 && !fl1.lv.faultOff && fl1.lv.ok == 0 &&
                         !fl1.focusSkipped && fa1.lv.on && fa1.lv.ok == 1 && fa1.focusSkipped && faultAfter == 0 &&
                         fl2.lv.faults == 2 && !fl2.lv.faultOff && fl3.lv.faults == 3 && fl3.lv.faultOff &&
                         fl3.lv.on && fa2.lv.on && fa2.lv.passes == 0 && !fa2.focusSkipped && fa3.lv.ok == 1 &&
                         fa3.focusSkipped && faultReset == 0;
    const int nOuter = differ(ngC, lgC) + differ(ngD, lgD), nFocus = differ(nC, lC) + differ(nD, lD);
    const bool nativeOk = arrDsv && nlv.passes == 1 && nlv.ok == 1 && nlv.native == 1 && nlv.copiedBack == 1 &&
                          lv.native == 0 && lv.copiedBack == 2 && nOuter == 0 && nFocus == 0;

    // B20 K4: the live pass in the corner layout. Outer 56 x 40 draws into its clones (oc: its own projection and
    // jitter), focus at the game's size 64 x 48 into the engine's textures (g_s.focus: the fake clones give none for
    // them; TestOriginal maps oc's textures to them). The slices are 64 x 48: slice 0 gets oc in its top-left corner
    // (the depth by a pass), view 0 draws there through its gated transform, the viewports at outer's size become the
    // slices' (D_Vp) and the pause at the 1/2 size targets keeps the game's. The PS reads its Load at uv * vpd and its
    // GatherRed at SV_Position * ssd.zw from outer's cbuffer (56 x 40): view 1 must read focus's screen textures at its
    // own pixels (the UV fix of K4 in PsRows).
    constexpr UINT kOW = 56, kOH = 40;
    static Set s_oc;
    float poC[16];
    OuterProj(poC);
    Jitter(poC, kJitter[0] / kOW, kJitter[1] / kOH);
    const bool cornerMade = MakeSet(s_oc, kOW, kOH, 0, poC);
    std::vector<uint64_t> crefC, crefD, ccC, ccD, cfC, cfD, cfH, cfHD;
    qvfr::mvrpass::TestLiveState clv{};
    unsigned cTwins = 0;
    // Mode 3 in the corner layout: outer's velocity pass (an R16G16 target of outer's size with outer's depth, outside
    // the focus groups) gets a conservative copy of outer's forward depth (the 2026-11-17 night artefacts); with the
    // zero depth bias here the copy equals the exact depth that went back. Another target with that depth: as it is.
    bool ovSwap = false, ovPlain = false;
    int ovDiff = -1;
    if (cornerMade) {
        auto startOc = [&] {
            ctx->ClearRenderTargetView(s_oc.rtv.Get(), kOuterColor);
            ctx->ClearDepthStencilView(s_oc.dsv.Get(), D3D11_CLEAR_DEPTH, kDepthLeft, 0);
        };
        startOc();
        DrawForward(s_oc);  // outer's reference: its own pass without MVR (no pass of the module runs)
        crefC = Read(s_oc.color.Get());
        crefD = Read(s_oc.depth.Get());
        startOc();
        Restore();  // focus's engine textures at the start (its color, the occluder's depth)
        ctx->ClearRenderTargetView(g_s.focus.halfRtv.Get(), mark);
        ctx->ClearDepthStencilView(g_s.focus.halfDsv.Get(), D3D11_CLEAR_DEPTH, 0.25f, 0);
        qvfr::mvrpass::TestOriginal([](ID3D11Resource* r) -> ID3D11Resource* {
            const Set& o = s_oc;
            const Set& f = g_s.focus;
            if (r == o.color.Get()) return f.color.Get();
            if (r == o.depth.Get()) return f.depth.Get();
            if (r == o.gt0.Get()) return f.gt0.Get();
            if (r == o.gt2.Get()) return f.gt2.Get();
            if (r == o.half.Get()) return f.half.Get();
            if (r == o.halfDepth.Get()) return f.halfDepth.Get();
            return r;
        });
        qvfr::mvrpass::SetSizes(kFW, kFH, kOW, kOH, kFW, kFH);
        const unsigned twinsBefore = qvfr::mvrpass::TestLiveGet().twinEntries;
        qvfr::mvrpass::OnFrameStart(true);
        qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kFW, kFH);
        qvfr::mvrpass::TestForwardLive(g_vtPhase3);
        g_outerSet = &s_oc;
        FakeTask outerK{g_vtPhase3};
        if (!qvfr::mvrpass::BeforeTask((uint8_t*)&outerK, 0)) RunTask(outerK);
        qvfr::mvrpass::AfterTask((uint8_t*)&outerK);
        g_outerSet = nullptr;
        clv = qvfr::mvrpass::TestLiveGet();
        cTwins = clv.twinEntries - twinsBefore;
        ccC = Read(s_oc.color.Get());
        ccD = Read(s_oc.depth.Get());
        cfC = Read(g_s.focus.color.Get());
        cfD = Read(g_s.focus.depth.Get());
        cfH = Read(g_s.focus.half.Get());
        cfHD = Read(g_s.focus.halfDepth.Get());
        ComPtr<ID3D11Texture2D> ovTex = Tex(kOW, kOH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET);
        ComPtr<ID3D11RenderTargetView> ovRtv;
        if (ovTex) dev->CreateRenderTargetView(ovTex.Get(), nullptr, &ovRtv);
        if (ovRtv) {
            ID3D11RenderTargetView* vr = ovRtv.Get();
            ctx->OMSetRenderTargets(1, &vr, s_oc.dsv.Get());
            ComPtr<ID3D11DepthStencilView> got;
            ctx->OMGetRenderTargets(0, nullptr, &got);
            ComPtr<ID3D11Resource> gr;
            if (got) got->GetResource(&gr);
            ComPtr<ID3D11Texture2D> gt;
            if (gr) gr.As(&gt);
            ovSwap = gt && gt.Get() != s_oc.depth.Get();
            if (ovSwap) {
                ctx->OMSetRenderTargets(0, nullptr, nullptr);
                const std::vector<uint64_t> cp = Read(gt.Get());
                ovDiff = cp.size() == ccD.size() ? 0 : -2;
                for (size_t i = 0; ovDiff >= 0 && i < cp.size(); ++i) ovDiff += cp[i] != ccD[i];
            }
            ID3D11RenderTargetView* orv = s_oc.rtv.Get();
            ctx->OMSetRenderTargets(1, &orv, s_oc.dsv.Get());
            got.Reset();
            gr.Reset();
            ctx->OMGetRenderTargets(0, nullptr, &got);
            if (got) got->GetResource(&gr);
            ovPlain = gr.Get() == (ID3D11Resource*)s_oc.depth.Get();
            ctx->OMSetRenderTargets(0, nullptr, nullptr);
        }
        qvfr::mvrpass::TestEnd();
        qvfr::mvrpass::SetSizes(0, 0, 0, 0, 0, 0);
        qvfr::mvrpass::TestOriginal(nullptr);
    }
    // The same corner pass with a draw at half of outer's size into the corner of its targets (the game's with DLSS SR):
    // the viewport becomes half of the slices', view 0 lands in outer's corner and view 1 in focus's, as each own pass.
    std::vector<uint64_t> qrefC, qrefD, qrefFC, qcC, qcD, qfC;
    qvfr::mvrpass::TestLiveState qlv{};
    if (cornerMade) {
        g_quarterDraw = true;
        ctx->ClearRenderTargetView(s_oc.rtv.Get(), kOuterColor);
        ctx->ClearDepthStencilView(s_oc.dsv.Get(), D3D11_CLEAR_DEPTH, kDepthLeft, 0);
        DrawForward(s_oc);
        qrefC = Read(s_oc.color.Get());
        qrefD = Read(s_oc.depth.Get());
        Restore();
        DrawForward(g_s.focus);  // focus's own pass with it
        qrefFC = Read(g_s.focus.color.Get());
        ctx->ClearRenderTargetView(s_oc.rtv.Get(), kOuterColor);
        ctx->ClearDepthStencilView(s_oc.dsv.Get(), D3D11_CLEAR_DEPTH, kDepthLeft, 0);
        Restore();
        ctx->ClearRenderTargetView(g_s.focus.halfRtv.Get(), mark);
        ctx->ClearDepthStencilView(g_s.focus.halfDsv.Get(), D3D11_CLEAR_DEPTH, 0.25f, 0);
        qvfr::mvrpass::TestOriginal([](ID3D11Resource* r) -> ID3D11Resource* {
            const Set& o = s_oc;
            const Set& f = g_s.focus;
            if (r == o.color.Get()) return f.color.Get();
            if (r == o.depth.Get()) return f.depth.Get();
            if (r == o.gt0.Get()) return f.gt0.Get();
            if (r == o.gt2.Get()) return f.gt2.Get();
            if (r == o.half.Get()) return f.half.Get();
            if (r == o.halfDepth.Get()) return f.halfDepth.Get();
            return r;
        });
        qvfr::mvrpass::SetSizes(kFW, kFH, kOW, kOH, kFW, kFH);
        qvfr::mvrpass::OnFrameStart(true);
        qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kFW, kFH);
        qvfr::mvrpass::TestForwardLive(g_vtPhase3);
        g_outerSet = &s_oc;
        FakeTask outerQ{g_vtPhase3};
        if (!qvfr::mvrpass::BeforeTask((uint8_t*)&outerQ, 0)) RunTask(outerQ);
        qvfr::mvrpass::AfterTask((uint8_t*)&outerQ);
        g_outerSet = nullptr;
        qlv = qvfr::mvrpass::TestLiveGet();
        qcC = Read(s_oc.color.Get());
        qcD = Read(s_oc.depth.Get());
        qfC = Read(g_s.focus.color.Get());
        qvfr::mvrpass::TestEnd();
        qvfr::mvrpass::SetSizes(0, 0, 0, 0, 0, 0);
        qvfr::mvrpass::TestOriginal(nullptr);
        g_quarterDraw = false;
    }
    // The displays' second draw: the corner pass with the displays, without and with the module, then focus's own pass.
    constexpr UINT kDW = kFW * 3 / 2, kDH = kFH * 3 / 2;  // DLSS's output size (render scale 2/3)
    struct DispRun {
        bool result = false;
        int covered = 0, behind = 0, coverOff = 0, colorOff = 0;
        float worst = 0;
    };
    DispRun drun[3];
    std::string dispWhy;
    int dispGame = -1, dispOwn = -1, dispEye = -1;
    bool dispEyes = false;  // without quad views: each eye takes its own displays once
    int dispGroup = 2;      // the eye group of a pass without MVR
    qvfr::displayredraw::TestState dst{}, dstFound{}, dstMany{};
    bool dispOffOk = false;
    if (cornerMade) {
        ComPtr<ID3DBlob> dispCode = Compile("Disp", "ps_5_0");
        constexpr UINT kTW = 256, kTH = 128;
        std::vector<uint32_t> texel((size_t)kTW * kTH);
        uint32_t rnd = 12345;
        for (uint32_t& t : texel) t = (rnd = rnd * 1664525 + 1013904223) | 0xFF000000u;
        std::vector<uint16_t> idx(kQuads * 6);
        for (size_t i = 0; i < idx.size(); ++i) idx[i] = (uint16_t)i;
        D3D11_BUFFER_DESC ib{(UINT)(idx.size() * 2), D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA ii{idx.data(), 0, 0};
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        D3D11_SAMPLER_DESC bs{};
        bs.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        bs.AddressU = bs.AddressV = bs.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        bs.MipLODBias = -2.0f;
        bs.MaxLOD = D3D11_FLOAT32_MAX;
        g_disp.tex = Tex(kTW, kTH, DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                         texel.data(), kTW * 4);
        // The reference: the same draws at the output size, no jitter, the texture with mip levels, no bias.
        D3D11_TEXTURE2D_DESC md{};
        ComPtr<ID3D11Texture2D> mipTex, refTex;
        ComPtr<ID3D11ShaderResourceView> mipSrv;
        ComPtr<ID3D11RenderTargetView> refRtv;
        ComPtr<ID3D11Buffer> refCam;
        ComPtr<ID3D11Texture2D> refDepth, viewTex;
        ComPtr<ID3D11DepthStencilView> refDsv;
        float pd[16];
        OuterProj(pd);
        float pdf[16];
        FocusProj(pd, sx, ox, sy, oy, pdf);
        D3D11_BUFFER_DESC cbd{64, D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA cbi{pdf, 0, 0};
        viewTex = Tex(320, 240, DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        bool dispMade = dispCode && g_disp.tex &&
                        SUCCEEDED(dev->CreatePixelShader(dispCode->GetBufferPointer(), dispCode->GetBufferSize(), nullptr,
                                                         &g_disp.ps)) &&
                        SUCCEEDED(dev->CreateBuffer(&ib, &ii, &g_disp.index)) &&
                        SUCCEEDED(dev->CreateShaderResourceView(g_disp.tex.Get(), &sv, &g_disp.srv)) &&
                        SUCCEEDED(dev->CreateSamplerState(&bs, &g_disp.biased)) &&
                        SUCCEEDED(dev->CreateBuffer(&cbd, &cbi, &refCam)) &&
                        viewTex && SUCCEEDED(dev->CreateShaderResourceView(viewTex.Get(), &sv, &g_disp.viewSrv));
        if (dispMade) {
            g_disp.tex->GetDesc(&md);
            md.MipLevels = 0;
            md.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
            sv.Texture2D.MipLevels = (UINT)-1;
            refTex = Tex(kDW, kDH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET);
            refDepth = Tex(kDW, kDH, DXGI_FORMAT_D32_FLOAT, D3D11_BIND_DEPTH_STENCIL);
            dispMade = refTex && refDepth &&
                       SUCCEEDED(dev->CreateDepthStencilView(refDepth.Get(), nullptr, &refDsv)) && SUCCEEDED(dev->CreateTexture2D(&md, nullptr, &mipTex)) &&
                       SUCCEEDED(dev->CreateShaderResourceView(mipTex.Get(), &sv, &mipSrv)) &&
                       SUCCEEDED(dev->CreateRenderTargetView(refTex.Get(), nullptr, &refRtv));
        }
        bool dispOff = false;  // [dlaa] displays_after_dlss=0
        auto run = [&](bool corner, unsigned frame, std::vector<uint64_t> out[2]) {
            ctx->ClearRenderTargetView(s_oc.rtv.Get(), kOuterColor);
            ctx->ClearDepthStencilView(s_oc.dsv.Get(), D3D11_CLEAR_DEPTH, kDepthLeft, 0);
            Restore();
            if (frame) qvfr::displayredraw::TestSetup(ctx.Get(), corner ? 0 : dispGroup, frame, kJitter);
            if (frame) qvfr::displayredraw::NoteOutput(!corner && dispGroup < 0 ? 0 : 3, kFW, kFH, kDW, kDH);
            if (frame && dispOff) qvfr::displayredraw::OnFrameStart(false);
            if (corner) {
                qvfr::mvrpass::TestOriginal([](ID3D11Resource* r) -> ID3D11Resource* {
                    const Set& o = s_oc;
                    const Set& f = g_s.focus;
                    if (r == o.color.Get()) return f.color.Get();
                    if (r == o.depth.Get()) return f.depth.Get();
                    if (r == o.gt0.Get()) return f.gt0.Get();
                    if (r == o.gt2.Get()) return f.gt2.Get();
                    if (r == o.half.Get()) return f.half.Get();
                    if (r == o.halfDepth.Get()) return f.halfDepth.Get();
                    return r;
                });
                qvfr::mvrpass::SetSizes(kFW, kFH, kOW, kOH, kFW, kFH);
                qvfr::mvrpass::OnFrameStart(true);
                qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kFW, kFH);
                qvfr::mvrpass::TestForwardLive(g_vtPhase3);
                g_outerSet = &s_oc;
                FakeTask t{g_vtPhase3};
                if (!qvfr::mvrpass::BeforeTask((uint8_t*)&t, 0)) RunTask(t);
                qvfr::mvrpass::AfterTask((uint8_t*)&t);
                g_outerSet = nullptr;
                const qvfr::mvrpass::TestLiveState lvd = qvfr::mvrpass::TestLiveGet();
                if (lvd.ok != 1) dispWhy = lvd.why.empty() ? "the live pass did not run" : lvd.why;
                qvfr::mvrpass::TestEnd();
                qvfr::mvrpass::SetSizes(0, 0, 0, 0, 0, 0);
                qvfr::mvrpass::TestOriginal(nullptr);
            } else {
                DrawForward(g_s.focus);
            }
            if (out) {
                out[0] = Read(corner ? s_oc.color.Get() : g_s.focus.depth.Get());
                out[1] = Read(g_s.focus.color.Get());
            }
        };
        auto unlike = [](const std::vector<uint64_t> a[2], const std::vector<uint64_t> b[2]) {
            int n = 0;
            for (int k = 0; k < 2; ++k) {
                if (a[k].size() != b[k].size() || a[k].empty()) return -2;
                for (size_t i = 0; i < a[k].size(); ++i) n += a[k][i] != b[k][i];
            }
            return n;
        };
        if (dispMade) {
            // What lies under the displays: focus's pass up to them, enlarged without the jitter.
            std::vector<uint64_t> under[2];
            run(false, 0, under);
            auto background = [&](UINT x, UINT y, float out[3]) {
                const float px = (x + 0.5f) * kFW / kDW + 0.5f * kJitter[0] - 0.5f;
                const float py = (y + 0.5f) * kFH / kDH - 0.5f * kJitter[1] - 0.5f;
                const int bx = (int)std::floor(px), by = (int)std::floor(py);
                for (int k = 0; k < 3; ++k) {
                    auto at = [&](int ax, int ay) {
                        const uint64_t v = under[1][(size_t)std::clamp(ay, 0, (int)kFH - 1) * kFW +
                                                    std::clamp(ax, 0, (int)kFW - 1)];
                        return Half((uint32_t)(v >> (16 * k)) & 0xFFFF);
                    };
                    const float fx = px - bx, fy = py - by;
                    out[k] = (at(bx, by) * (1 - fx) + at(bx + 1, by) * fx) * (1 - fy) +
                             (at(bx, by + 1) * (1 - fx) + at(bx + 1, by + 1) * fx) * fy;
                }
            };
            // The reference in two parts: the added part over black where nothing opaque lies (alpha 1 there, 2 where
            // both are, 1 where only the opaque one is; the opaque quads alone tell them apart).
            ctx->CopySubresourceRegion(mipTex.Get(), 0, 0, 0, 0, g_disp.tex.Get(), 0, nullptr);
            ctx->GenerateMips(mipSrv.Get());
            auto reference = [&](bool added, bool occluder) {
                const float zero[4] = {};
                ctx->ClearRenderTargetView(refRtv.Get(), zero);
                ID3D11RenderTargetView* r = refRtv.Get();
                ctx->OMSetRenderTargets(0, nullptr, refDsv.Get());
                D3D11_VIEWPORT vp{0, 0, (float)kDW, (float)kDH, 0, 1};
                ctx->RSSetViewports(1, &vp);
                ctx->IASetInputLayout(nullptr);
                ctx->RSSetState(g_s.rs.Get());
                ctx->OMSetDepthStencilState(g_s.ds.Get(), 0);
                // The depth focus's pass starts with (MakeStart): the occluder in the top left quarter.
                ctx->ClearDepthStencilView(refDsv.Get(), D3D11_CLEAR_DEPTH, kDepthLeft, 0);
                ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                ctx->VSSetShader(g_s.vsOcc.Get(), nullptr, 0);
                ctx->PSSetShader(nullptr, nullptr, 0);
                if (occluder) ctx->Draw(4, 0);
                ctx->OMSetRenderTargets(1, &r, refDsv.Get());
                ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                ctx->VSSetShader(g_s.vs.Get(), nullptr, 0);
                ctx->VSSetConstantBuffers(0, 1, refCam.GetAddressOf());
                if (added) {
                    DrawDisplays(ctx.Get(), mipSrv.Get(), g_s.linear.Get());
                } else {
                    ctx->IASetIndexBuffer(g_disp.index.Get(), DXGI_FORMAT_R16_UINT, 0);
                    ctx->PSSetShader(g_disp.ps.Get(), nullptr, 0);
                    ctx->DrawIndexed(12 * 6, 12 * 6, 0);
                }
                ctx->OMSetRenderTargets(0, nullptr, nullptr);
                ID3D11ShaderResourceView* none = nullptr;
                ctx->PSSetShaderResources(0, 1, &none);
                return Read(refTex.Get());
            };
            const std::vector<uint64_t> full = reference(true, true), opaque = reference(false, true),
                                        open = reference(true, false);
            g_dispDraw = true;
            std::vector<uint64_t> off[2], on[2];
            // The displays' meshes are found within 8 frames; every later frame draws them again.
            for (unsigned f = 0; f < qvfr::displayredraw::kTurns; ++f) run(false, 2 + f, nullptr);
            dstFound = qvfr::displayredraw::TestGet();
            for (int k = 0; k < 3; ++k) {
                qvfr::displayredraw::TestSetup(nullptr, -1, 0, nullptr);
                run(k == 0, 0, off);
                ID3D11ShaderResourceView* srv[2] = {};
                if (k == 2) {
                    // The first eye of the frame with other content in the display's texture.
                    dispGroup = -1;
                    const std::vector<uint32_t> blank((size_t)kTW * kTH, 0xFF000000u);
                    ctx->UpdateSubresource(g_disp.tex.Get(), 0, nullptr, blank.data(), kTW * 4, 0);
                    run(false, 10 + k, on);
                    dispEyes = qvfr::displayredraw::Result(0, kDW, kDH, srv) && !qvfr::displayredraw::Result(0, kDW, kDH, srv);
                    ctx->UpdateSubresource(g_disp.tex.Get(), 0, nullptr, texel.data(), kTW * 4, 0);
                }
                run(k == 0, 10 + k, on);
                (k == 0 ? dispGame : k == 1 ? dispOwn : dispEye) = unlike(off, on);
                DispRun& d = drun[k];
                d.result = qvfr::displayredraw::Result(k == 2 ? 0 : 3, kDW, kDH, srv);
                if (!d.result) continue;
                std::vector<uint64_t> got, cov;
                for (int i = 0; i < 2; ++i) {
                    ComPtr<ID3D11Resource> r;
                    srv[i]->GetResource(&r);
                    ComPtr<ID3D11Texture2D> t;
                    r.As(&t);
                    D3D11_TEXTURE2D_DESC td{};
                    t->GetDesc(&td);
                    if (i == 0) {
                        got = Read(t.Get(), td.ArraySize - 1);
                    } else {
                        ComPtr<ID3D11Texture2D> cpu = Tex(kDW, kDH, DXGI_FORMAT_R24G8_TYPELESS, 0);
                        ctx->CopySubresourceRegion(cpu.Get(), 0, 0, 0, 0, t.Get(), td.ArraySize - 1, nullptr);
                        D3D11_MAPPED_SUBRESOURCE m{};
                        if (SUCCEEDED(ctx->Map(cpu.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                            for (UINT y = 0; y < kDH; ++y)
                                for (UINT x = 0; x < kDW; ++x)
                                    cov.push_back(((const uint8_t*)m.pData)[(size_t)y * m.RowPitch + x * 4 + 3]);  // the stencil
                            ctx->Unmap(cpu.Get(), 0);
                        }
                    }
                }
                if (got.size() != full.size() || cov.size() != full.size()) {
                    d.result = false;
                    continue;
                }
                // Without the view's border pixels: the viewport moved by a fraction of a pixel ends before one.
                for (UINT y = 1; y + 1 < kDH; ++y)
                    for (UINT x = 1; x + 1 < kDW; ++x) {
                        const size_t i = (size_t)y * kDW + x;
                        const bool want = full[i] != 0, isOpaque = opaque[i] != 0;
                        // The occluder's edges: its depth is known to a render pixel.
                        if (std::abs((int)x - (int)kDW / 2) <= 3 || std::abs((int)y - (int)kDH / 2) <= 3) continue;
                        d.covered += want;
                        d.behind += !want && open[i] != 0;
                        d.coverOff += want != (cov[i] == 1);
                        if (!want || cov[i] != 1) continue;
                        float bg[3] = {};
                        if (!isOpaque) background(x, y, bg);
                        float err = 0;
                        for (int c = 0; c < 3; ++c)
                            err = std::max(err, std::fabs(Half((uint32_t)(got[i] >> (16 * c)) & 0xFFFF) -
                                                          Half((uint32_t)(full[i] >> (16 * c)) & 0xFFFF) - bg[c]));
                        d.worst = std::max(d.worst, err);
                        d.colorOff += err > 0.03f;
                    }
            }
            dst = qvfr::displayredraw::TestGet();
            // Another mesh in every frame: every draw is looked at in the end, also a mesh never seen.
            dispGroup = 2;
            unsigned f = 0;
            for (; f < 600 && !qvfr::displayredraw::TestGet().all; ++f) {
                g_dispMesh = (int)f;
                run(false, 100 + f, nullptr);
            }
            const unsigned long long before = qvfr::displayredraw::TestGet().draws;
            for (unsigned i = 0; i < qvfr::displayredraw::kTurns; ++i) {
                g_dispMesh = (int)(f + i);
                run(false, 100 + f + i, nullptr);
            }
            dstMany = qvfr::displayredraw::TestGet();
            dstMany.draws -= before;
            // Switched off: the meshes known from before are not drawn again either.
            const unsigned long long beforeOff = qvfr::displayredraw::TestGet().draws;
            dispOff = true;
            for (unsigned i = 0; i < qvfr::displayredraw::kTurns; ++i) run(false, 800 + i, nullptr);
            ID3D11ShaderResourceView* offSrv[2] = {};
            dispOffOk = qvfr::displayredraw::TestGet().draws == beforeOff && !qvfr::displayredraw::Result(3, kDW, kDH, offSrv);
            dispOff = false;
            g_dispMesh = -1;
            g_dispDraw = false;
            qvfr::displayredraw::TestSetup(nullptr, -1, 0, nullptr);
            qvfr::displayredraw::Shutdown();
        } else {
            dispWhy = "objects";
        }
        Restore();
    }
    // The sizes the game's buffers and displays had in one run: focus 1416x1187 -> 2113x1771, outer 1521x1277 -> 3018x2530.
    const UINT views[4][2] = {{1416, 1187}, {2113, 1771}, {1521, 1277}, {3018, 2530}};
    const struct {
        UINT w, h;
        bool view;
    } sizes[] = {{1521, 1277, true}, {3018, 2530, true}, {708, 593, true},   {760, 638, true},  {996, 835, true},
                 {1750, 1467, true}, {1024, 512, false}, {1024, 1024, false}, {512, 256, false}, {800, 480, false}};
    bool sizesOk = true;
    for (const auto& z : sizes) sizesOk = sizesOk && qvfr::displayredraw::IsViewTexture(z.w, z.h, views, 4) == z.view;
    bool dispOk = dispWhy.empty() && sizesOk && dispGame == 0 && dispOwn == 0 && dispEye == 0 &&
                  dispEyes && !dst.dead && !dst.all && dst.draws - dstFound.draws == 8 && dst.own - dstFound.own == 6 &&
                  dstFound.draws >= 2 && dstFound.draws <= 16 && dstMany.all && !dstMany.dead &&
                  dstMany.draws == 2 * qvfr::displayredraw::kTurns && dispOffOk;
    for (const DispRun& d : drun)
        dispOk = dispOk && d.result && d.covered > (int)(kDW * kDH) / 10 && d.behind > 300 && d.coverOff * 100 <= d.covered &&
                 d.colorOff * 100 <= d.covered;
    printf("  displays drawn again at the output size %ux%u: draws %llu (without MVR %llu), not drawn %llu%s%s, sizes %s; the "
           "pass's targets with and without it: corner %d, own pass %d, second eye %d px differ; meshes that keep changing "
           "%s (%llu draws); switched off: %s (%s)\n",
           kDW, kDH, dst.draws - dstFound.draws, dst.own - dstFound.own, dst.skips,
           dispWhy.empty() ? "" : ": ", dispWhy.c_str(),
           sizesOk ? "ok" : "WRONG", dispGame, dispOwn, dispEye, dstMany.all ? "all drawn" : "NOT NOTICED", dstMany.draws,
           dispOffOk ? "none" : "STILL DRAWN", dispOk ? "OK" : "WRONG");
    for (int k = 0; k < 3; ++k)
        printf("    %s: %s, %d px covered, %d behind the occluder, coverage %d px off, colour %d px off by > 0.03 (max %.4f)\n",
               k == 0 ? "outer's pass, view 1" : k == 1 ? "focus's own pass" : "without quad views, the second eye",
               drun[k].result ? "drawn" : "NO RESULT", drun[k].covered, drun[k].behind,
               drun[k].coverOff, drun[k].colorOff, drun[k].worst);
    // The corner pass with a draw into the 1/2 size targets by a PS without screen inputs (mvr_forward_other in the
    // corner layout, the game's particles with DLSS SR): their copies at half of the slices with outer's in the corner;
    // outer's 1/2 size target and depth as its own pass, focus's 1/2 size clones as focus's own pass.
    std::vector<uint64_t> hcRef, hcRefD, hcO, hcOD, hcF, hcFD, hcRefC, hcC, hcFocusC;  // C: with the overlay
    qvfr::mvrpass::TestLiveState hclv{};
    if (cornerMade) {
        g_halfDraw = true;
        g_halfPs = g_s.half.Get();
        ctx->ClearRenderTargetView(s_oc.rtv.Get(), kOuterColor);
        ctx->ClearDepthStencilView(s_oc.dsv.Get(), D3D11_CLEAR_DEPTH, kDepthLeft, 0);
        g_overPs = g_s.over.Get();
        DrawForward(s_oc);
        hcRefC = Read(s_oc.color.Get());
        hcRef = Read(s_oc.half.Get());
        hcRefD = Read(s_oc.halfDepth.Get());
        ctx->ClearRenderTargetView(s_oc.rtv.Get(), kOuterColor);
        ctx->ClearDepthStencilView(s_oc.dsv.Get(), D3D11_CLEAR_DEPTH, kDepthLeft, 0);
        Restore();
        ctx->ClearRenderTargetView(g_s.focus.halfRtv.Get(), mark);
        ctx->ClearDepthStencilView(g_s.focus.halfDsv.Get(), D3D11_CLEAR_DEPTH, 0.25f, 0);
        qvfr::mvrpass::TestOriginal([](ID3D11Resource* r) -> ID3D11Resource* {
            const Set& o = s_oc;
            const Set& f = g_s.focus;
            if (r == o.color.Get()) return f.color.Get();
            if (r == o.depth.Get()) return f.depth.Get();
            if (r == o.gt0.Get()) return f.gt0.Get();
            if (r == o.gt2.Get()) return f.gt2.Get();
            if (r == o.half.Get()) return f.half.Get();
            if (r == o.halfDepth.Get()) return f.halfDepth.Get();
            return r;
        });
        qvfr::mvrpass::SetSizes(kFW, kFH, kOW, kOH, kFW, kFH);
        qvfr::mvrpass::OnFrameStart(true);
        qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kFW, kFH);
        qvfr::mvrpass::TestForwardLive(g_vtPhase3);
        g_outerSet = &s_oc;
        FakeTask outerHc{g_vtPhase3};
        if (!qvfr::mvrpass::BeforeTask((uint8_t*)&outerHc, 0)) RunTask(outerHc);
        qvfr::mvrpass::AfterTask((uint8_t*)&outerHc);
        g_outerSet = nullptr;
        hclv = qvfr::mvrpass::TestLiveGet();
        hcC = Read(s_oc.color.Get());
        hcFocusC = Read(g_s.focus.color.Get());
        g_overPs = nullptr;
        hcO = Read(s_oc.half.Get());
        hcOD = Read(s_oc.halfDepth.Get());
        hcF = Read(g_s.focus.half.Get());
        hcFD = Read(g_s.focus.halfDepth.Get());
        qvfr::mvrpass::TestEnd();
        qvfr::mvrpass::SetSizes(0, 0, 0, 0, 0, 0);
        qvfr::mvrpass::TestOriginal(nullptr);
        g_halfDraw = false;
        g_halfPs = nullptr;
    }
    // O3 in the corner layout: outer L's CForwardRender after the corner live pass, its transparent objects (zero PS)
    // into focus's targets as view 1. Mode 1 copies the corners in and out; mode 2 keeps what the live pass left and,
    // with objects that write no depth, skips the depth's copies back and out: the same targets as mode 1. Last mode 2
    // with DLSS SR's scene sizes (outer's render size smaller than the game's, the views at the game's size).
    struct O3Corner {
        qvfr::mvrpass::TestLiveState lv;
        std::vector<uint64_t> liveC, oc, od, fc, fd;
    };
    // mode 1, mode 2, mode 2 and mode 1 without depth writes, mode 2 without them with SR; the last one again with a
    // low-resolution object after the resolve, at half of outer's view size (the scene phase is over): focus draws its own
    O3Corner o3c[6];
    if (cornerMade) {
        ComPtr<ID3D11Texture2D> vt = Tex(kOW, kOH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET);
        if (vt) dev->CreateRenderTargetView(vt.Get(), nullptr, &g_fwdTVel);
        for (int i = 0; i < 32; ++i) g_vtFwdRender[i] = (void*)&FakeFinish;
        g_vtFwdRender[0x48 / 8] = (void*)&FwdRenderExecute;
        qvfr::mvrpass::SetForwardRenderVtable((uintptr_t)g_vtFwdRender);
        ComPtr<ID3D11DepthStencilState> noWrite;
        D3D11_DEPTH_STENCIL_DESC nw{};
        nw.DepthEnable = TRUE;
        nw.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        nw.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
        dev->CreateDepthStencilState(&nw, &noWrite);
        // View 0 through the corner's transform rounds its depth like view 1 (B20 K4: a few 1e-6 off outer's own
        // pass): the second draw at outer's depth test would leave some of the objects' pixels.
        D3D11_DEPTH_STENCIL_DESC tail{};
        tail.DepthFunc = D3D11_COMPARISON_ALWAYS;
        tail.FrontFace = tail.BackFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP,
                                          D3D11_COMPARISON_ALWAYS};
        dev->CreateDepthStencilState(&tail, &g_fwdTTail);
        auto run = [&](int mode, bool writes, bool sr) {
            O3Corner r;
            qvfr::mvrpass::SetForwardTransparent(mode);
            g_fwdTNoWrite = writes ? nullptr : noWrite;
            ctx->ClearRenderTargetView(s_oc.rtv.Get(), kOuterColor);
            ctx->ClearDepthStencilView(s_oc.dsv.Get(), D3D11_CLEAR_DEPTH, kDepthLeft, 0);
            Restore();
            ctx->ClearRenderTargetView(g_s.focus.halfRtv.Get(), mark);
            ctx->ClearDepthStencilView(g_s.focus.halfDsv.Get(), D3D11_CLEAR_DEPTH, 0.25f, 0);
            qvfr::mvrpass::TestOriginal([](ID3D11Resource* r) -> ID3D11Resource* {
                g_fwdTTailAsks += g_fwdTTailOn;
                const Set& o = s_oc;
                const Set& f = g_s.focus;
                if (r == o.color.Get()) return f.color.Get();
                if (r == o.depth.Get()) return f.depth.Get();
                if (r == o.gt0.Get()) return f.gt0.Get();
                if (r == o.gt2.Get()) return f.gt2.Get();
                if (r == o.half.Get()) return f.half.Get();
                if (r == o.halfDepth.Get()) return f.halfDepth.Get();
                return r;
            });
            if (sr) {
                qvfr::mvrpass::SetSizes(kFW, kFH, kFW, kFH, kFW, kFH);
                qvfr::mvrpass::SetSceneSizes(kOW, kOH, kFW, kFH);
                qvfr::mvrpass::SetSrActive(true);
            } else {
                qvfr::mvrpass::SetSizes(kFW, kFH, kOW, kOH, kFW, kFH);
            }
            qvfr::mvrpass::OnFrameStart(true);
            qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kFW, kFH);
            qvfr::mvrpass::TestForwardLive(g_vtPhase3);
            g_outerSet = &s_oc;
            FakeTask live{g_vtPhase3};
            if (!qvfr::mvrpass::BeforeTask((uint8_t*)&live, 0)) RunTask(live);
            qvfr::mvrpass::AfterTask((uint8_t*)&live);
            r.liveC = Read(g_s.focus.color.Get());
            g_fwdTHalf = 1;
            FakeTask t{g_vtFwdRender};
            if (!qvfr::mvrpass::BeforeTask((uint8_t*)&t, 0)) RunTask(t);
            qvfr::mvrpass::AfterTask((uint8_t*)&t);
            g_outerSet = nullptr;
            r.lv = qvfr::mvrpass::TestLiveGet();
            r.oc = Read(s_oc.color.Get());
            r.od = Read(s_oc.depth.Get());
            r.fc = Read(g_s.focus.color.Get());
            r.fd = Read(g_s.focus.depth.Get());
            qvfr::mvrpass::TestEnd();
            qvfr::mvrpass::SetSrActive(false);
            qvfr::mvrpass::SetSceneSizes(0, 0, 0, 0);
            qvfr::mvrpass::SetSizes(0, 0, 0, 0, 0, 0);
            qvfr::mvrpass::TestOriginal(nullptr);
            return r;
        };
        o3c[0] = run(1, true, false);
        o3c[1] = run(2, true, false);
        o3c[2] = run(2, false, false);
        o3c[3] = run(1, false, false);
        o3c[4] = run(2, false, true);
        g_fwdTLate = &g_s.focus;
        o3c[5] = run(2, false, true);
        g_fwdTLate = nullptr;
        g_fwdTNoWrite.Reset();
        g_fwdTTail.Reset();
        qvfr::mvrpass::SetForwardTransparent(2);
        qvfr::mvrpass::SetForwardRenderVtable(0);
        g_fwdTVel.Reset();
    }
    // B20 K5b: the same corner pass with focus's screen texture gt0 as slice 1 of a three-slice array (a G-buffer color
    // with mvr_gbuffer_slices; slices 0 and 2 hold something else). The patched PS declares a Texture2D, which no view of
    // an array is: view 1 must read the slice through a texture of its own. Focus's targets as in the corner run above.
    static ComPtr<ID3D11Texture2D> s_gtArr;
    std::vector<uint64_t> kfC, kfD;
    qvfr::mvrpass::TestLiveState klv{};
    if (cornerMade) {
        D3D11_TEXTURE2D_DESC ad{};
        g_s.focus.gt0->GetDesc(&ad);
        ad.ArraySize = 3;
        std::vector<float> other((size_t)ad.Width * ad.Height * 4, 7.0f);
        if (SUCCEEDED(dev->CreateTexture2D(&ad, nullptr, &s_gtArr))) {
            for (UINT k : {0u, 2u})
                ctx->UpdateSubresource(s_gtArr.Get(), D3D11CalcSubresource(0, k, 1), nullptr, other.data(), ad.Width * 16, 0);
            ctx->CopySubresourceRegion(s_gtArr.Get(), D3D11CalcSubresource(0, 1, 1), 0, 0, 0, g_s.focus.gt0.Get(), 0,
                                       nullptr);
            ctx->ClearRenderTargetView(s_oc.rtv.Get(), kOuterColor);
            ctx->ClearDepthStencilView(s_oc.dsv.Get(), D3D11_CLEAR_DEPTH, kDepthLeft, 0);
            Restore();
            ctx->ClearRenderTargetView(g_s.focus.halfRtv.Get(), mark);
            ctx->ClearDepthStencilView(g_s.focus.halfDsv.Get(), D3D11_CLEAR_DEPTH, 0.25f, 0);
            qvfr::mvrpass::TestOriginal([](ID3D11Resource* r) -> ID3D11Resource* {
                const Set& o = s_oc;
                const Set& f = g_s.focus;
                if (r == o.color.Get()) return f.color.Get();
                if (r == o.depth.Get()) return f.depth.Get();
                if (r == o.gt0.Get()) return s_gtArr.Get();
                if (r == o.gt2.Get()) return f.gt2.Get();
                if (r == o.half.Get()) return f.half.Get();
                if (r == o.halfDepth.Get()) return f.halfDepth.Get();
                return r;
            });
            qvfr::mvrpass::TestNative(nullptr, nullptr, [](ID3D11Resource* r, int, uint32_t* w, uint32_t* h) {
                if (r != s_oc.gt0.Get() && r != s_gtArr.Get()) return 0;
                if (w) *w = kFW;
                if (h) *h = kFH;
                return 1;
            });
            qvfr::mvrpass::SetSizes(kFW, kFH, kOW, kOH, kFW, kFH);
            qvfr::mvrpass::OnFrameStart(true);
            qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kFW, kFH);
            qvfr::mvrpass::TestForwardLive(g_vtPhase3);
            g_outerSet = &s_oc;
            FakeTask outerK5{g_vtPhase3};
            if (!qvfr::mvrpass::BeforeTask((uint8_t*)&outerK5, 0)) RunTask(outerK5);
            qvfr::mvrpass::AfterTask((uint8_t*)&outerK5);
            g_outerSet = nullptr;
            klv = qvfr::mvrpass::TestLiveGet();
            kfC = Read(g_s.focus.color.Get());
            kfD = Read(g_s.focus.depth.Get());
            qvfr::mvrpass::TestEnd();
            qvfr::mvrpass::TestNative(nullptr, nullptr);
            qvfr::mvrpass::SetSizes(0, 0, 0, 0, 0, 0);
            qvfr::mvrpass::TestOriginal(nullptr);
        }
    }
    // B20 K5b, B11: the velocity pass's linear depth as a view of slice 1 of an R32 three-slice array is found with its
    // slice; a view of all three slices is not.
    bool k5bDepthOk = false;
    {
        ComPtr<ID3D11Texture2D> la = Tex(kFW, kFH, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_SHADER_RESOURCE);
        D3D11_TEXTURE2D_DESC ld{};
        if (la) la->GetDesc(&ld);
        la.Reset();
        ld.ArraySize = 3;
        ComPtr<ID3D11ShaderResourceView> one, all;
        if (ld.Width && SUCCEEDED(dev->CreateTexture2D(&ld, nullptr, &la))) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = DXGI_FORMAT_R32_FLOAT;
            sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            sv.Texture2DArray = {0, 1, 1, 1};
            dev->CreateShaderResourceView(la.Get(), &sv, &one);
            sv.Texture2DArray = {0, 1, 0, 3};
            dev->CreateShaderResourceView(la.Get(), &sv, &all);
        }
        if (one && all) {
            UINT s1 = 9, s2 = 9;
            ID3D11ShaderResourceView* v = one.Get();
            ctx->PSSetShaderResources(0, 1, &v);
            ID3D11Texture2D* f1 = qvfr::mvrpass::TestLinearDepth(ctx.Get(), kFW, kFH, &s1);
            v = all.Get();
            ctx->PSSetShaderResources(0, 1, &v);
            ID3D11Texture2D* f2 = qvfr::mvrpass::TestLinearDepth(ctx.Get(), kFW, kFH, &s2);
            ID3D11ShaderResourceView* none = nullptr;
            ctx->PSSetShaderResources(0, 1, &none);
            k5bDepthOk = f1 == la.Get() && s1 == 1 && !f2;
        }
    }
    printf("  B20 K5b, B11: the linear depth as one slice of an array found with its slice, a view of all slices not "
           "(%s)\n", k5bDepthOk ? "OK" : "WRONG");
    int k5bDiff = 0;
    if (kfC.size() != cfC.size() || kfD.size() != cfD.size() || kfC.empty()) {
        k5bDiff = 1 << 30;
    } else {
        for (size_t i = 0; i < kfC.size(); ++i) k5bDiff += kfC[i] != cfC[i] || kfD[i] != cfD[i];
    }
    const bool k5bOk = cornerMade && klv.passes == 1 && klv.ok == 1 && k5bDiff == 0 && k5bDepthOk;
    const int opx = (int)(kOW * kOH);
    int cOuterC = 0, cOuterD = 0, cFC = 0, cFD = 0, cHalf = 0, cHalfD = 0, cCovered = 0;
    float cOuterMax = 0, cOuterDMax = 0;
    for (size_t i = 0; i < crefC.size() && i < ccC.size() && i < ccD.size() && i < crefD.size(); ++i) {
        const float d = MaxHalfDiff(ccC[i], crefC[i]);
        cOuterMax = std::max(cOuterMax, d);
        cOuterC += d > 2.0f / 255;
        const float dd = std::fabs(AsFloat(ccD[i]) - AsFloat(crefD[i]));
        cOuterDMax = std::max(cOuterDMax, dd);
        cOuterD += dd > 1e-5f;
    }
    for (size_t i = 0; i < cfC.size() && i < refFC.size() && i < cfD.size(); ++i) {
        cFC += MaxHalfDiff(cfC[i], refFC[i]) > 0.02f;
        cFD += std::fabs(AsFloat(cfD[i]) - AsFloat(refFD[i])) > 1e-5f;
        cCovered += cfC[i] != startF[i];
    }
    for (uint64_t v : cfH) cHalf += v != 0;
    for (uint64_t v : cfHD) cHalfD += AsFloat(v) != 1.0f;
    const int fpx = (int)(kFW * kFH);
    // By instancing outer is drawn as without the module: exact, so its velocity pass needs no conservative copy.
    const bool ovOk = g_smokeInstancing ? !ovSwap && cOuterMax == 0 && cOuterDMax == 0 : ovSwap && ovDiff == 0;
    const bool cornerOk = cornerMade && clv.passes == 1 && clv.ok == 1 && crefC.size() == (size_t)opx &&
                          ccC.size() == (size_t)opx && cfC.size() == (size_t)fpx && cOuterC * 100 <= opx &&
                          cOuterD * 100 <= opx && cCovered > fpx / 3 && cFC * 100 <= fpx && cFD * 100 <= fpx &&
                          cfH.size() == (size_t)(kFW / 2) * (kFH / 2) && cHalf == 0 && cHalfD == 0 &&
                          clv.otherClears == 2 && clv.otherClearMisses == 0 && cTwins == 4 && ovOk &&
                          ovPlain;
    // The quarter draw: outer as its own pass, focus as its own pass, and it drew there (focus differs from the run
    // without it).
    int qOuterC = 0, qOuterD = 0, qFC = 0, qDrawn = 0;
    for (size_t i = 0; i < qrefC.size() && i < qcC.size() && i < qcD.size() && i < qrefD.size(); ++i) {
        qOuterC += MaxHalfDiff(qcC[i], qrefC[i]) > 2.0f / 255;
        qOuterD += std::fabs(AsFloat(qcD[i]) - AsFloat(qrefD[i])) > 1e-5f;
    }
    for (size_t i = 0; i < qfC.size() && i < qrefFC.size() && i < refFC.size(); ++i) {
        qFC += MaxHalfDiff(qfC[i], qrefFC[i]) > 0.02f;
        qDrawn += qrefFC[i] != refFC[i];
    }
    const bool quarterOk = cornerMade && qlv.passes == 1 && qlv.ok == 1 && qcC.size() == (size_t)opx &&
                           qfC.size() == (size_t)fpx && qOuterC * 100 <= opx && qOuterD * 100 <= opx &&
                           qFC * 100 <= fpx && qDrawn > fpx / 16;
    int hcOuter = 0, hcOuterD = 0, hcFC = 0, hcFD1 = 0, hcCovered = 0;
    for (size_t i = 0; i < hcRef.size() && i < hcO.size() && i < hcOD.size() && i < hcRefD.size(); ++i) {
        hcOuter += MaxHalfDiff(hcO[i], hcRef[i]) > 2.0f / 255;
        hcOuterD += std::fabs(AsFloat(hcOD[i]) - AsFloat(hcRefD[i])) > 1e-5f;
    }
    for (size_t i = 0; i < hcF.size() && i < refFHalf.size() && i < hcFD.size() && i < refFHalfD.size(); ++i) {
        hcCovered += refFHalf[i] != 0;
        hcFC += MaxHalfDiff(hcF[i], refFHalf[i]) > 0.02f;
        hcFD1 += std::fabs(AsFloat(hcFD[i]) - AsFloat(refFHalfD[i])) > 1e-5f;
    }
    const int hcOpx = (int)((kOW / 2) * (kOH / 2)), hcFpx = (int)((kFW / 2) * (kFH / 2));
    const int hcOverO = over(hcC, hcRefC, 2.0f / 255), hcOverF = over(hcFocusC, refFOver[0], 0.02f);
    printf("  corner layout, the 1/2 size target laid over the pass's own: such draws %u; outer vs its own pass %d px by > "
           "2/255, focus vs its own pass %d px by > 0.02 (%s)\n",
           hclv.composites, hcOverO, hcOverF,
           hcOverO * 100 <= (int)(kOW * kOH) && hcOverF * 100 <= (int)(kFW * kFH) ? "OK" : "WRONG");
    const bool cornerHalfOk = cornerMade && hclv.composites == 1 && hcOverO * 100 <= (int)(kOW * kOH) &&
                              hcOverF * 100 <= (int)(kFW * kFH) && hclv.passes == 1 && hclv.ok == 1 && hclv.otherDraws == 1 &&
                              hclv.otherTargets == 2 && hcO.size() == (size_t)hcOpx && hcF.size() == (size_t)hcFpx &&
                              hcOuter * 100 <= hcOpx && hcOuterD * 100 <= hcOpx && hcCovered > hcFpx / 3 &&
                              hcFC * 100 <= hcFpx && hcFD1 * 100 <= hcFpx;
    const MsCheck msaa = RunMsaa(sx, ox, sy, oy, cornerMade ? &s_oc : nullptr);  // B12, B20 K5
    qvfr::mvrpass::SetForward(false);
    qvfr::mvrpass::TestDepthBias(-1, 0.0f, false);
    const int lpx = (int)(kFW * kFH);
    int lOuter = 0, lC1 = 0, lCBig = 0, lD1 = 0, lHalf = 0, lHalfD = 0;
    float lMax = 0;
    for (size_t i = 0; i < refC.size() && i < lgC.size() && i < lgD.size(); ++i)
        lOuter += lgC[i] != refC[i] || lgD[i] != refD[i];
    for (size_t i = 0; i < lC.size() && i < refFC.size(); ++i) {
        const float d = MaxHalfDiff(lC[i], refFC[i]);
        lC1 += d > 0;
        lCBig += d > 0.02f;
        lMax = std::max(lMax, d);
        lD1 += std::fabs(AsFloat(lD[i]) - AsFloat(refFD[i])) > 1e-5f;
    }
    for (uint64_t v : lH) lHalf += v != 0;  // the pass cleared the 1/2 size target to 0
    for (uint64_t v : lHD) lHalfD += AsFloat(v) != 1.0f;
    const bool liveOk = lv.passes == 1 && lv.ok == 1 && !liveOuterSkip && buildSkip && liveFocusSkip && finishes == 2 &&
                        lv.focusSkipped == 1 && lv.buildSkipped == 1 && lv.otherClears == 2 &&
                        lv.otherClearMisses == 0 && lC.size() == (size_t)lpx && lOuter == 0 && lCBig * 100 <= lpx &&
                        lD1 * 100 <= lpx && lHalf == 0 && lHalfD == 0 && lH.size() == (size_t)(kFW / 2) * (kFH / 2) &&
                        lv.twinEntries == 4 && velOk && plainOk && lv.velBinds == 2;
    // The focus group's "outer's forward of this frame" needs its G-buffer decision too (FromOuterWhy): not here.
    int o3ClearPx = 0;  // mode 2 with focus's color cleared between: its pixels of the copied-in clear
    for (size_t i = 0; i < o3m2c.fc.size() && i < o3m1.fc.size(); ++i) o3ClearPx += o3m2c.fc[i] != o3m1.fc[i];
    const bool o3KeepOk = o3m1.lv.transparentKept == 0 && o3m1.lv.transparentBackSkips == 0 &&
                          o3m2.lv.transparentKept >= 3 && o3m2.lv.transparentBackSkips == 1 &&
                          o3m2.lv.transparentOutSkips == 1 && !o3m2.lv.transparentDepthWritten && o3Same(o3m1, o3m2) &&
                          o3m2c.lv.transparentKept + 1 == o3m2.lv.transparentKept && o3ClearPx > 0 &&
                          o3m2w.lv.transparentKept == o3m2.lv.transparentKept &&
                          o3m2w.lv.transparentDepthWritten && o3m2w.lv.transparentBackSkips == 0 &&
                          o3m2w.lv.transparentOutSkips == 0 && o3Same(o3m1w, o3m2w);
    const bool o3Ok = o3SpriteOk && o3KeepOk && o3a.transparentPasses == 1 && o3a.transparentOk == 0 && o3LowResSame && o3b.transparentPasses == 2 &&
                      o3b.transparentOk == 1 && o3Zeros > 0 && o3Zeros == o3Changed && o3OuterZeros == 0 &&
                      o3DepthOff == 0;
    auto o3cSame = [](const O3Corner& a, const O3Corner& b) {
        return !a.fc.empty() && a.oc == b.oc && a.od == b.od && a.fc == b.fc && a.fd == b.fd;
    };
    const O3Corner &cm1 = o3c[0], &cm2 = o3c[1], &cm2n = o3c[2], &cm1n = o3c[3], &csr = o3c[4];
    int o3cZeros = 0, o3cChanged = 0, o3cOuterZeros = 0, o3cDepthOff = 0;
    for (size_t i = 0; i < cm1.fc.size() && i < cm1.liveC.size(); ++i) {
        o3cZeros += cm1.fc[i] == 0 && cm1.liveC[i] != 0;
        o3cChanged += cm1.fc[i] != cm1.liveC[i];
    }
    for (uint64_t v : cm1.oc) o3cOuterZeros += v == 0;
    for (size_t i = 0; i < cm1.fd.size() && i < cfD.size(); ++i) o3cDepthOff += cm1.fd[i] != cfD[i];
    const bool o3cLateOk = o3c[5].lv.transparentPasses == 1 && o3c[5].lv.transparentOk == 0 && !o3c[5].fc.empty() &&
                           o3c[5].fc == o3c[5].liveC;
    const bool o3cOk = g_fwdTTailAsks == 0 && cornerMade && cm1.lv.transparentPasses == 1 && cm1.lv.transparentOk == 1 &&
                       cm1.lv.transparentKept == 0 && o3cZeros > 0 && o3cZeros == o3cChanged && o3cOuterZeros == 0 &&
                       o3cDepthOff == 0 && cm2.lv.transparentOk == 1 && cm2.lv.transparentKept >= 3 &&
                       o3cSame(cm1, cm2) && cm2n.lv.transparentOk == 1 && cm2n.lv.transparentBackSkips == 1 &&
                       cm2n.lv.transparentOutSkips == 1 && !cm2n.lv.transparentDepthWritten && o3cSame(cm1n, cm2n) &&
                       csr.lv.transparentOk == 1 && csr.lv.transparentKept == cm2n.lv.transparentKept &&
                       o3cSame(cm2n, csr) && o3cLateOk;
    const int velPx = (int)(kFW * kFH);
    const bool velSkipOk = g_fill.calls == 1 && g_fill.eye == 0 && g_fill.depth == g_s.focus.gt2.Get() &&
                           g_fill.target == velTex.Get() && lv.velFilled == 1 && lv.velSkippedDraws == 2 &&
                           lv.velDrawn == 0 && velQuarter == velPx / 4 && velMarked == velPx - velPx / 4 &&
                           velOther == 0 && fillWhyOn && fillWhyDepth && fillWhySkip;

    // B13: outer L's G-buffer pass (CPhase1Render) with a PS that reads the live track map like the game's: view 1 (the
    // corner of slice 1 of the color copy) must read outer's map in the focus window (texel = outer UV of the focus
    // pixel) with mvr_gbuffer_ps, and reads it elsewhere without it; slice 0 equals the pass without the module.
    struct GbufRun {
        qvfr::mvrpass::TestState st;
        std::vector<uint64_t> s1, game;
        bool ran = false;
    };
    auto runGbuf = [&](bool on) {
        GbufRun r;
        qvfr::mvrpass::SetGbufferPs(on);
        qvfr::mvrpass::OnFrameStart(true);
        qvfr::mvrpass::SetWindow(0, true, sx, ox, sy, oy, kW, kH);
        FakeTask g1{g_vtPhase1};
        r.ran = !qvfr::mvrpass::BeforeTask((uint8_t*)&g1, 0);
        if (r.ran) RunTask(g1);
        qvfr::mvrpass::AfterTask((uint8_t*)&g1);
        r.st = qvfr::mvrpass::TestGet();
        r.game = Read(g_s.game.color.Get());
        for (int k = 0; k < 8; ++k) {
            ID3D11Texture2D* a = qvfr::mvrpass::TestArray(k);
            if (!a) continue;
            D3D11_TEXTURE2D_DESC d{};
            a->GetDesc(&d);
            if (d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && d.Width == kW && d.Height == kH && d.ArraySize == 2 &&
                d.SampleDesc.Count == 1)  // not the MSAA run's copies (B12)
                r.s1 = Read(a, 1);
        }
        qvfr::mvrpass::TestEnd();
        return r;
    };
    const GbufRun gOff = runGbuf(false), gOn = runGbuf(true);
    qvfr::mvrpass::SetGbufferPs(true);
    DrawGbuf(g_s.game);  // the reference: outside any pass the module leaves the draws alone
    const std::vector<uint64_t> refG = Read(g_s.game.color.Get());
    // A covered pixel has alpha 1; the expected texel is outer's UV of the focus pixel's centre.
    auto gbufCheck = [&](const GbufRun& r, int& covered, int& wrong, float& maxErr) {
        covered = wrong = 0;
        maxErr = 0;
        if (r.s1.size() != (size_t)kW * kH) return;
        for (UINT y = 0; y < kFH; ++y)
            for (UINT x = 0; x < kFW; ++x) {
                const uint64_t p = r.s1[(size_t)y * kW + x];
                if (Half((uint32_t)(p >> 48) & 0xFFFF) != 1.0f) continue;
                ++covered;
                const float eu = (float)((1 + kX0) / 2 + (x + 0.5) / kFW * (kX1 - kX0) / 2);
                const float ev = (float)((1 - kY1) / 2 + (y + 0.5) / kFH * (kY1 - kY0) / 2);
                const float e = std::max(std::fabs(Half((uint32_t)p & 0xFFFF) - eu),
                                         std::fabs(Half((uint32_t)(p >> 16) & 0xFFFF) - ev));
                maxErr = std::max(maxErr, e);
                wrong += e > 1e-3f;
            }
    };
    int gCovOn = 0, gWrongOn = 0, gCovOff = 0, gWrongOff = 0, gOuterOn = 0, gOuterOff = 0;
    float gMaxOn = 0, gMaxOff = 0;
    gbufCheck(gOn, gCovOn, gWrongOn, gMaxOn);
    gbufCheck(gOff, gCovOff, gWrongOff, gMaxOff);
    for (size_t i = 0; i < refG.size(); ++i) {
        gOuterOn += i >= gOn.game.size() || gOn.game[i] != refG[i];
        gOuterOff += i >= gOff.game.size() || gOff.game[i] != refG[i];
    }
    const int gpx = (int)(kFW * kFH);
    const bool gbufOk = gbufPsOk && gOn.ran && gOff.ran && gOn.st.stashValid && gOn.st.gbufPsDraws == 1 &&
                        gOn.st.gbufPsKept == 0 && gOn.st.liveTrack && gOn.st.srvMisses == 0 &&
                        gOff.st.gbufPsDraws == 0 && !gOff.st.liveTrack && gCovOn > gpx / 3 && gCovOff == gCovOn &&
                        gWrongOn == 0 && gWrongOff > gCovOff / 2 && gOuterOn == 0 && gOuterOff == 0 &&
                        refG.size() == (size_t)kW * kH;

    int warnings = 0, expected = 0;
    if (info) {
        for (UINT64 i = 0, n = info->GetNumStoredMessages(); i < n; ++i) {
            SIZE_T size = 0;
            info->GetMessage(i, nullptr, &size);
            std::vector<char> buf(size);
            auto* msg = (D3D11_MESSAGE*)buf.data();
            if (FAILED(info->GetMessage(i, msg, &size)) || msg->Severity > D3D11_MESSAGE_SEVERITY_WARNING) continue;
            const std::string text(msg->pDescription, strnlen(msg->pDescription, msg->DescriptionByteLength));
            if (text.find("(SV_RenderTargetArrayIndex,0) as input, but it is not provided") != std::string::npos ||
                text.find("(QVFR_VIEW,0) as input, but it is not provided") != std::string::npos) {
                ++expected;
                continue;
            }
            ++warnings;
            printf("D3D11 debug layer: %s\n", text.c_str());
        }
    }

    const int px = (int)(kFW * kFH);
    const bool countsOk = shadersOk && !outerSkip && st.outerDone && !st.failed && st.stashed == 2 &&
                          st.draws == 3 && st.plainDraws == 1 && st.psPatchedDraws == 2 && st.srvMisses == 0 &&
                          st.pauses == 1 && st.pausedDraws == 1 && st.pausedClears == 2 &&
                          st.copyIns == 2 && st.mapFailures == 0 && st.viewsFailures == 0 && st.copiedBack == 2 &&
                          !focusSkip && st2.focusDone && ownOff == 0;
    const bool outerOk = outerC == 0 && outerD == 0 && outerH == 0 && gH.size() == refH.size();
    const bool focusOk = clonesChanged == 0 && covered > px / 3 && occluded > px / 8 && occOurs == occluded &&
                         cBig * 100 <= px && dOff * 100 <= px;
    unsigned long long trkChecks = 0, trkMis = 0;
    qvfr::mvrpass::TestStateCheck(trkChecks, trkMis);
    const unsigned long long psReads = qvfr::sunfx::PsReads();
    const bool trackOk = trkChecks > 0 && trkMis == 0;
    const bool rSkipOk = OuterRSkipOk();
    const bool ok = rSkipOk && countsOk && outerOk && focusOk && liveOk && o3Ok && o3LateOk && o3FaultOk && o3cOk && velSkipOk && gbufOk &&
                    nativeOk && fourSlicesOk && msaa.ok && ltOk && ltMvrOk && trackOk && cornerOk && k5bOk && halfOk && overOk &&
                    gbufFwdOk && faultOk && quarterOk && cornerHalfOk && mipOk && dispOk && !warnings;
    printf("  texture mip bias, outer -2, focus -1 (sampler %s): before %.3f, the live pass's draws %s, after %.3f (ok %u); "
           "changed to -1.5 and -0.5: %s, after %.3f; a fault at its end: draws %s, after %.3f (faults %u); outer -1, "
           "focus -2: draws %s, after %.3f; without the live pass: draws %s; with outer's CForwardRender (ok %u): draws %s, "
           "its rest %s (%s)\n",
           mipMade ? "made" : "NOT MADE", mipOn.before, MipBiasProbe::Text(mipOn.draws).c_str(), mipOn.after, mipOn.ok,
           MipBiasProbe::Text(mipLive.draws).c_str(), mipLive.after, MipBiasProbe::Text(mipFault.draws).c_str(),
           mipFault.after, mipFault.faults, MipBiasProbe::Text(mipLow.draws).c_str(), mipLow.after,
           MipBiasProbe::Text(mipOff.draws).c_str(), mipO3.transparentOk, MipBiasProbe::Text(mipO3.draws).c_str(),
           MipBiasProbe::Text(mipO3.tail).c_str(), mipOk ? "OK" : "WRONG");
    printf("  focus L's G-buffer task after the pass (mvr_gbuffer_with_forward): from outer %s, after the fallen-back "
           "pass %s (%s)\n",
           hOn.gbufSkipped ? "skipped" : "DRAWN", hOff.gbufSkipped ? "SKIPPED" : "drawn by the group",
           gbufFwdOk ? "OK" : "WRONG");
    printf("  live pass with a draw into the 1/2 size target (PS %s): passes %u, ok %u (%s), draws there with two views "
           "%u, targets into focus's clones %u; outer's 1/2 size target and depth vs without MVR %d px, its color vs the "
           "live run %d px differ; focus's 1/2 size clone vs focus's own pass (%d covered): color %d px by > 0.02 (max "
           "%.4f), depth %d px off; with mvr_forward_other off: ok %u (%s) (%s)\n",
           halfInfo.kind == qvfr::mvrps::Kind::NotNeeded ? "without screen inputs" : "WITH SCREEN INPUTS",
           hOn.lv.passes, hOn.lv.ok, hOn.lv.why.empty() ? "-" : hOn.lv.why.c_str(), hOn.lv.otherDraws,
           hOn.lv.otherTargets, hOuter, hColor, hCovered, hCBig, hMax, hDOff, hOff.lv.ok,
           hOff.lv.why.empty() ? "-" : hOff.lv.why.c_str(), halfOk ? "OK" : "WRONG");
    printf("  a fault in the end of the live pass: MVR %s, faults %u, focus's own pass %s; the next pass ok %u, focus "
           "skipped %s, %d px off the live run; after three faults the live pass %s (passes %u, focus's own %s); after "
           "the reset ok %u, %d px off (%s)\n",
           fl1.lv.on ? "on" : "OFF", fl1.lv.faults, fl1.focusSkipped ? "SKIPPED" : "run", fa1.lv.ok,
           fa1.focusSkipped ? "yes" : "NO", faultAfter, fl3.lv.faultOff ? "off" : "ON", fa2.lv.passes,
           fa2.focusSkipped ? "SKIPPED" : "run", fa3.lv.ok, faultReset, faultOk ? "OK" : "WRONG");
    printf("  corner layout with a draw into the 1/2 size targets (mvr_forward_other): passes %u, ok %u (%s), draws there "
           "with two views %u, targets into focus's clones %u; outer's 1/2 size target vs its own pass: color %d, depth %d "
           "px off; focus's 1/2 size clone vs focus's own pass (%d covered): color %d px by > 0.02, depth %d px off (%s)\n",
           hclv.passes, hclv.ok, hclv.why.empty() ? "-" : hclv.why.c_str(), hclv.otherDraws, hclv.otherTargets, hcOuter,
           hcOuterD, hcCovered, hcFC, hcFD1, cornerHalfOk ? "OK" : "WRONG");
    printf("  corner layout with a draw at half of outer's size: passes %u, ok %u (%s); outer vs its own pass: color %d, "
           "depth %d px off; focus vs its own pass %d px by > 0.02, %d px drawn there (%s)\n",
           qlv.passes, qlv.ok, qlv.why.empty() ? "-" : qlv.why.c_str(), qOuterC, qOuterD, qFC, qDrawn,
           quarterOk ? "OK" : "WRONG");
    printf("  B20 K5b: the same with focus's screen texture as slice 1 of a three-slice array: passes %u, ok %u (%s); "
           "focus's color and depth vs the corner run %d px differ (%s)\n",
           klv.passes, klv.ok, klv.why.empty() ? "-" : klv.why.c_str(), k5bDiff, k5bOk ? "OK" : "WRONG");
    printf("  B20 K4: live pass in the corner layout (outer %ux%u, focus at the game's size %ux%u): passes %u, ok %u "
           "(%s); outer vs its own pass: color %d px by > 2/255 (max %.4f), depth %d px off (max %.2g); focus vs its own "
           "pass: %d px covered, color %d px by > 0.02, depth %d px off; 1/2 clears %u (missed %u), left %d / %d px; "
           "noted for focus R's twins %u; outer's velocity pass on a copy %s (vs the depth that went back %d px "
           "differ), another target on outer's depth %s (%s)\n",
           kOW, kOH, kFW, kFH, clv.passes, clv.ok, clv.why.empty() ? "-" : clv.why.c_str(), cOuterC, cOuterMax,
           cOuterD, cOuterDMax, cCovered, cFC, cFD, clv.otherClears, clv.otherClearMisses, cHalf, cHalfD, cTwins,
           ovSwap ? "yes" : "NO", ovDiff, ovPlain ? "as it is" : "SWAPPED", cornerOk ? "OK" : "WRONG");
    printf("  O1 step 3: MVR draws with the PS state from the hooks, checked against PS*Get*: %llu, mismatches %llu; "
           "PS read back %llu times (%s)\n",
           trkChecks, trkMis, psReads, trackOk ? "OK" : "WRONG");
    printf("%s", msaa.text.c_str());
    printf("  B19: focus's live track map: outer's drawn %s, focus R without the forward from outer drawn %s (%s); "
           "focus L's build skipped %s, render skipped %s; draws checked %llu, reads of the map %llu then %llu (stopped "
           "%s), after CEndEye %llu more checked; after the stop the build runs %s, resumed %s (%s)\n",
           ltOuterSkip ? "NO" : "yes", ltRSkip ? "NO" : "yes", ltR.why.c_str(), ltBuildSkip ? "yes" : "NO",
           ltRenderSkip ? "yes" : "NO", ltA.checked - lt0.checked, ltA.reads - lt0.reads, ltB.reads - lt0.reads,
           ltB.stopped ? "yes" : "NO", ltC.checked - ltB.checked, ltAgainSkip ? "NO" : "yes",
           ltResumed ? "yes" : "NO", ltOk ? "OK" : "WRONG");
    printf("  mvr_livetrack_mvr: outer's live track pass with MVR: passes %u, into focus's clones %u (%s), draws %u, "
           "copied in %u, back %u; focus's color %s the live forward pass's, its depth %s, outer's color %s, depth %s; "
           "early run skipped %s; focus's map at the game's size: %s (%s), draws %u, back %u, covered %.3f of it (the "
           "corner %.3f), %zu px outside the corner, its depth %s, outer's %s, early run skipped %s; a draw reading a "
           "target of the pass: %s, outer's targets %s, early run wanted %s; the same at the game's size: %s (%s), "
           "outer's targets %s, focus's map before the draw %s, its target of the draw %s, early run skipped %s, in "
           "compare mode %s; compare mode: pass "
           "%s, focus's clone %s, early run wanted %s; with DLSS SR no pass %s, early run wanted %s (%s)\n",
           ltm.passes - ltm0.passes, ltm.ok - ltm0.ok, ltm.why.empty() ? "-" : ltm.why.c_str(), ltm.draws, ltm.copyIns,
           ltm.copiedBack, mC == lC ? "as" : "NOT AS", mD == ltStartFD ? "untouched" : "CHANGED",
           mgC == lgC ? "as before" : "CHANGED", mgD == lgD ? "as before" : "CHANGED", ltEarlySkipped ? "yes" : "NO",
           ltf.ok == ltm.ok + 1 ? "into the clone" : "FAILED", ltf.why.empty() ? "-" : ltf.why.c_str(), ltf.draws,
           ltf.copiedBack, ltShareFull, ltShareCorner, ltOutside, fD == fStartD ? "untouched" : "CHANGED",
           fgC == lgC && fgD == lgD ? "as before" : "CHANGED", ltFullEarlySkipped ? "yes" : "NO",
           selfMade ? "the pass fell back" : "NOT DETECTED", selfA == plainA && selfB == plainB ? "as without MVR" : "DIFFER",
           selfEarly ? "yes" : "NO", fsState.ok == ltf.ok + 1 ? "done" : "FAILED",
           fsState.ok == ltf.ok + 1 || fsState.why.empty() ? "-" : fsState.why.c_str(), fsA == plainA && fsB == plainB ? "as without MVR" : "DIFFER",
           fsFA == fC ? "as the full run" : "DIFFERS", fsFB == fsRef ? "as the draw by hand" : "DIFFERS",
           fsEarly ? "NO" : "yes", fsCmpOk ? "ok" : "FAILED", ltCmpState.ok == ltSelf.ok + 1 ? "ok" : "FAILED", ltCmpClone ? "untouched" : "WRITTEN", ltCmpEarly ? "yes" : "NO",
           ltSrState.passes == ltCmpState.passes ? "yes" : "NO", ltSrEarly ? "yes" : "NO", ltMvrOk ? "OK" : "WRONG");
    printf("  mvr_livetrack_mvr on the game's three-slice arrays: asked for %s; outer L %s (%s), outer R %s (%s), "
           "targets on slices %u / %u, copied in %u / %u, back %u / %u; slice 0 %s, focus L's slice %s, focus R's %s; "
           "early runs skipped %s (%s)\n",
           ltWantOk ? "yes" : "NO", sl0.ok == fsState.ok + 2 ? "ok" : "FAILED", sl0.why.empty() ? "-" : sl0.why.c_str(),
           sl1.ok == sl0.ok + 1 ? "ok" : "FAILED", sl1.why.empty() ? "-" : sl1.why.c_str(), sl0.sliceTargets,
           sl1.sliceTargets, sl0.copyIns, sl1.copyIns, sl0.copiedBack, sl1.copiedBack,
           slA[0] == plainA && slB[0] == plainB ? "as without MVR" : "DIFFERS",
           slA[1] == fsFA && slB[1] == fsFB ? "as the full run" : "DIFFERS",
           slA[2] == fsFA && slB[2] == fsFB ? "as the full run" : "DIFFERS", !slEarly[0] && !slEarly[1] ? "yes" : "NO",
           ltSlicesOk ? "OK" : "WRONG");
    printf("  live pass with outer's depth as an array of four slices: %s\n", fourSlicesOk ? "OK" : "WRONG");
    printf("  B17: live pass with outer's depth as the game's own two-slice array: %s, targets as the arrays %u (before "
           "%u), copied back %u (before %u); outer %d px, focus's clones %d px differ from the live run (%s)\n",
           nlv.ok ? "ok" : "FAILED", nlv.native, lv.native, nlv.copiedBack, lv.copiedBack, nOuter, nFocus,
           nativeOk ? "OK" : "WRONG");
    printf("MVR forward: %s; PS %s (globalTexture0 in t%u, globalTexture2 in t%u), VS %s; outer pass %s%s%s, stash %d "
           "targets, binds %u, copy-ins %u, map failures %u, draws %u (one view %u, patched PS %u, PS slot 3 rebinds "
           "%u, screen textures without a clone %u), copied back %u, SetMultiViewMode failures %u; paused %u times "
           "(draws %u, clears %u) (%s)\n",
           ok ? "PASS" : "FAIL", psInfo.kind == qvfr::mvrps::Kind::Patched ? "patched" : "NOT PATCHED", psInfo.slot[0],
           psInfo.slot[2], qvfr::mvrvs::IsPatched(g_s.vs.Get()) ? "patched" : "NOT PATCHED",
           st.outerDone ? "done" : "NOT RUN", st.why.empty() ? "" : ": ", st.why.c_str(), st.stashed, st.binds,
           st.copyIns, st.mapFailures, st.draws, st.plainDraws, st.psPatchedDraws, st.psCbRebinds, st.srvMisses,
           st.copiedBack, st.viewsFailures, st.pauses, st.pausedDraws, st.pausedClears, countsOk ? "OK" : "WRONG");
    printf("  outer vs the pass without MVR: color %d, depth %d, 1/2 size target %d px differ (%s)\n", outerC, outerD,
           outerH, outerOk ? "OK" : "WRONG");
    printf("  view 1 vs focus's own pass (%ux%u): %d px covered, occluder quarter %d px kept in own, %d in ours; color "
           "%d px differ (%d by > 0.02, max %.4f), depth %d px off; clones changed by outer's pass %d px; focus's own "
           "run %s, %d px off its reference (%s)\n",
           kFW, kFH, covered, occluded, occOurs, cOff, cBig, cMax, dOff, clonesChanged,
           st2.focusDone ? "compared" : "NOT COMPARED", ownOff, focusOk ? "OK" : "WRONG");
    printf("  live (B9d): outer pass %u, into the clones %u%s%s; outer vs without MVR %d px; clones vs focus's own pass: "
           "color %d px differ (%d by > 0.02, max %.4f), depth %d px off; 1/2 size clone cleared %s (%d / %d px off), "
           "clears repeated %u (shared %u); focus build %s, CPhase3Render %s (finishes %d); clones noted for focus R's "
           "twins %u; velocity pass on the copy %s (binds %u), other targets on the clone %s (%s)\n",
           lv.passes, lv.ok, lv.why.empty() ? "" : ": ", lv.why.c_str(), lOuter, lC1, lCBig, lMax, lD1,
           lHalf || lHalfD ? "WRONG" : "ok", lHalf, lHalfD, lv.otherClears, lv.otherClearMisses,
           buildSkip ? "skipped" : "RUN", liveFocusSkip ? "skipped" : "RUN", finishes, lv.twinEntries,
           velOk ? "yes" : "NO", lv.velBinds, plainOk ? "yes" : "NO", liveOk ? "OK" : "WRONG");
    printf("  velocity pass with outer's vectors (B11): fill calls %d (eye %d, linear depth %s, target %s), passes "
           "filled %u, draws skipped %u, passes drawn %u; target: drawn quarter %d / %d px, marker %d / %d px, other "
           "%d px; fill refused up front in mode 2 %s, with the skip off %s, none in mode 3 %s (%s)\n",
           g_fill.calls, g_fill.eye, g_fill.depth == g_s.focus.gt2.Get() ? "ok" : "WRONG",
           g_fill.target == velTex.Get() ? "ok" : "WRONG", lv.velFilled, lv.velSkippedDraws, lv.velDrawn, velQuarter,
           velPx / 4, velMarked, velPx - velPx / 4, velOther, fillWhyDepth ? "yes" : "NO", fillWhySkip ? "yes" : "NO",
           fillWhyOn ? "yes" : "NO", velSkipOk ? "OK" : "WRONG");
    printf("  G-buffer PS with the live track map (B13): PS %s (map in t%u); on: pass %s, stash %s, draws with view 1's "
           "rows %u, kept %u, map read %s, misses %u, view 1 %d px covered, %d off (max %.5f), slice 0 %d px off; off: "
           "draws %u, view 1 %d px covered, %d off (max %.3f), slice 0 %d px off (%s)\n",
           gbufInfo.kind == qvfr::mvrps::Kind::Patched ? "patched" : "NOT PATCHED", gbufInfo.slot[qvfr::mvrps::kLiveTrack],
           gOn.ran ? "ran" : "SKIPPED", gOn.st.stashValid ? "valid" : "INVALID", gOn.st.gbufPsDraws,
           gOn.st.gbufPsKept, gOn.st.liveTrack ? "yes" : "NO", gOn.st.srvMisses, gCovOn, gWrongOn, gMaxOn, gOuterOn,
           gOff.st.gbufPsDraws, gCovOff, gWrongOff, gMaxOff, gOuterOff, gbufOk ? "OK" : "WRONG");
    printf("  debug layer %s, %d warnings, %d expected linkage reports\n", debugLayer ? "on" : "not installed", warnings,
           expected);
    printf("  O3 outer's CForwardRender: with low-resolution objects passes %u, into focus's clones %u, focus's color %s; "
           "then passes %u, into focus's clones %u, focus's color: %d px of the transparent objects (%d changed), depth "
           "%d px changed, outer's color zeros after the pair's second draw %d; focus's why: %s (%s)\n",
           o3a.transparentPasses, o3a.transparentOk, o3LowResSame ? "unchanged" : "CHANGED", o3b.transparentPasses,
           o3b.transparentOk, o3Zeros, o3Changed, o3DepthOff, o3OuterZeros, o3Why ? o3Why : "none",
           o3Ok ? "OK" : "WRONG");
    printf("  O3 mode 2 (copies kept): copy-ins skipped %u (mode 1: %u), depth back / out skipped %u / %u, depth written "
           "%s, same targets as mode 1: %s; focus's color cleared between: skipped %u, %d px differ from mode 1; "
           "objects writing depth: skipped %u, back / out skipped %u / %u, same as mode 1: %s (%s)\n",
           o3m2.lv.transparentKept, o3m1.lv.transparentKept, o3m2.lv.transparentBackSkips,
           o3m2.lv.transparentOutSkips, o3m2.lv.transparentDepthWritten ? "YES" : "no",
           o3Same(o3m1, o3m2) ? "yes" : "NO", o3m2c.lv.transparentKept, o3ClearPx, o3m2w.lv.transparentKept,
           o3m2w.lv.transparentBackSkips, o3m2w.lv.transparentOutSkips, o3Same(o3m1w, o3m2w) ? "yes" : "NO",
           o3KeepOk ? "OK" : "WRONG");
    printf("  O3 soft sprites (the screen UV divided in the vertex shader): %u pass, %d px of focus's own, %d differ (%s)\n",
           o3s.lv.transparentOk, spritePx, spriteOff, o3SpriteOk ? "OK" : "WRONG");
    printf("  O3 late objects: a frame with low-resolution objects into focus's clones %u of %u; focus's own "
           "CForwardRender draws: first segment %u, forward color after it %u, low-resolution target %u; the queue cut to "
           "type 3 and put back %s (%s)\n",
           o3l.lv.transparentOk, o3l.lv.transparentPasses, o3l.lv.focusFirst, o3l.lv.focusLate, o3l.lv.focusHalf,
           LateQueueOk() ? "yes" : "NO", o3LateOk ? "OK" : "WRONG");
    printf("  O3 with a fault in the end of outer's CForwardRender: focus draws its own objects, the next frame goes on, "
           "after three O3 off and the live forward pass on (%s)\n", o3FaultOk ? "OK" : "WRONG");
    printf("  O3 in the corner layout: mode 1 into focus's targets %u of %u, focus's color: %d px of the transparent "
           "objects (%d changed), depth %d px off the live pass's, outer's color zeros %d; mode 2: copy-ins skipped %u, "
           "same as mode 1: %s; without depth writes: back / out skipped %u / %u, same as mode 1: %s; with DLSS SR's "
           "scene sizes: into focus's targets %u, skipped %u, same: %s; a low-resolution object after the resolve: into "
           "focus's targets %u, focus's color %s; clones asked for at binds after the MVR part %d (%s)\n",
           cm1.lv.transparentOk, cm1.lv.transparentPasses, o3cZeros, o3cChanged, o3cDepthOff, o3cOuterZeros,
           cm2.lv.transparentKept, o3cSame(cm1, cm2) ? "yes" : "NO", cm2n.lv.transparentBackSkips,
           cm2n.lv.transparentOutSkips, o3cSame(cm1n, cm2n) ? "yes" : "NO", csr.lv.transparentOk,
           csr.lv.transparentKept, o3cSame(cm2n, csr) ? "yes" : "NO", o3c[5].lv.transparentOk,
           o3c[5].fc == o3c[5].liveC ? "unchanged" : "CHANGED", g_fwdTTailAsks, o3cOk ? "OK" : "WRONG");
    printf("  mvr_outer_r_skip: outer R's four tasks skipped, focus R's as after them (%s)\n", rSkipOk ? "OK" : "WRONG");
    return ok ? 0 : 1;
}
