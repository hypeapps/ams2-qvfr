// --four-views: outer L's passes with the four views (mvr_pass.h SetFourViews, four_views.h) on a real D3D11 device, without
// the game and without SteamVR.
// Fake tasks draw a frame of both eyes the way the engine does: per outer group CLiveTrackBuildCommandThread, CLiveTrackRender,
// CPhase1BuildCommandThread and CPhase1Render, both eyes into the same targets, then the focus groups' CPhase1 pair. The
// constants lie in one large buffer whose windows the draws bind to slots 0, 12 and 13, slot 12 only for the stage that reads
// it (another camera's window is left there), and the shaders have the game's constant buffers by name. The G-buffer has three
// targets and a depth; its tail draws the sun's mask, objects into the mask with a second camera (another size, so another
// jitter) and the rays. CSSAORender and CPhase2Render draw the ambient occlusion, lay it over the G-buffer's color and draw the
// lights, for focus early in outer's group as quad runs them. The eye's CPhase3Render then binds its color with the G-buffer's depth, draws the clouds into a
// target of half the size and objects whose pixel shader reads the G-buffer and the live track map by screen position.
// Every frame is drawn the old way (each eye's own passes with focus) and with the four views, and all four views are
// compared: outer L bit for bit, the others but for the rounding of the right eye's matrices at edges.
// Layouts: the game's single textures, the game's textures as arrays of four slices, DLSS SR (outer in smaller clones, the
// corner layout, focus's live track maps from early runs).
// Then what must end the four views without losing an object: a draw whose shader the patch refuses (in each pass and in the
// tail), a shader not ready yet, other sizes, the setting off and on, exceptions, a wrong camera of the right eye. What must
// not end them: a target only bound, the forward passes. They start again after every stop but an exception.
// Mode 2 (only watched): the frames are the old way's bit for bit and all obstacles of a frame are counted.
#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "clones.h"
#include "context_hooks.h"
#include "display_redraw.h"
#include "four_views.h"
#include "mvr_pass.h"
#include "mvr_ps.h"
#include "mvr_vs.h"
#include "smoke_device.h"
#include "sun_fx.h"

using Microsoft::WRL::ComPtr;
namespace mp = qvfr::mvrpass;
namespace fv = qvfr::fourviews;

namespace {

const char kHlsl[] = R"(
cbuffer COMMON_BUFFER1 : register(b13) {
  row_major float4x4 worldViewProj; float4 encryptionKey; row_major float4x4 world, worldView, worldI, prevWorld, prevWorldView, prevWorldViewProj;
};
cbuffer COMMON_BUFFER2 : register(b12) {
  row_major float4x4 view, viewI, projMatrix, viewProj, viewProjI, globalMatrix0;
  float4 screenSpaceDimensions, frustumDimensions, padA[3], viewportPixelDimensions, padB[13], bonnetReflectionAndClamp, padD[2];
  float3 worldCameraPos; float padC;
  row_major float4x4 prevView, prevProjMatrix, prevViewProj;
  float4 cameraJitter; float emissiveTextureControl;
};
cbuffer _GLOBAL_ : register(b0) { float3 sunScreenPos; float exposure; float4 tint; float2 viewportScale; };
Texture2D GLOBAL_liveTrackTextureMap_tex : register(t3);
Texture2D<float> globalTexture2 : register(t0);
Texture2D displayTex : register(t0);
Texture2D globalTexture0 : register(t6);
Texture2D<float> globalTexture3 : register(t7);
Texture2D globalTexture1 : register(t8);
Texture2D globalTexture4 : register(t9);
Texture2D motionBlurMap_tex : register(t10);
Texture2D<float> sunlightMaskMap_tex : register(t1);
Texture2D inputTextureMap_tex : register(t4);
Texture2D maskTextureMap_tex : register(t5);
SamplerState smp : register(s0);

// The velocity pass: a value for the camera's motion, an object's own.
float4 PSCamVel(float4 pos : SV_Position) : SV_Target { return float4(500, 500, 0, 0); }
float4 PSObjVel(float4 pos : SV_Position) : SV_Target { return float4(tint.xy, 0, 0); }

struct V { float4 pos : SV_Position; float4 a : TEXCOORD0; float4 b : TEXCOORD1; };
float4 Local(uint id, out float2 uv) {
  const float2 c[6] = {float2(0,0), float2(1,0), float2(0,1), float2(0,1), float2(1,0), float2(1,1)};
  uint q = id / 6;
  uv = (float2(q % 12, q / 12) + c[id % 6]) / 12;
  float2 p = uv * 2 - 1;
  return float4(p, 0.35 * sin(p.x * 3) * cos(p.y * 2), 1);
}
V VSObj(uint id : SV_VertexID) {
  V o; float2 uv; float4 p = Local(id, uv);
  o.pos = mul(p, worldViewProj);
  o.a = float4(mul(p, worldView).xyz, 1);
  o.b = float4(uv, 0, 1);
  return o;
}
V VSCam(uint id : SV_VertexID) {
  V o; float2 uv; float4 w = mul(Local(id, uv), world);
  o.pos = mul(w, viewProj);
  o.a = float4(worldCameraPos - w.xyz, 1);
  o.b = float4(uv, 1, 1);
  return o;
}
V VSInst(uint id : SV_VertexID, uint inst : SV_InstanceID, float4 at : PLACE) {
  V o; float2 uv; float4 p = Local(id, uv);
  p.xyz = p.xyz * 0.3 + at.xyz + float3(0, inst * 0.05, 0);
  o.pos = mul(p, worldViewProj);
  o.a = float4(mul(p, worldView).xyz, 1);
  o.b = float4(uv, at.w, 1);
  return o;
}
// 27 output registers: room for the four instances' outputs, not for those of an instance per eye with Multi-View Rendering.
struct VW { V v; float4 more[24] : TEXCOORD2; };
VW VSWide(uint id : SV_VertexID) {
  VW o; o.v = VSObj(id);
  [unroll] for (int k = 0; k < 24; ++k) o.more[k] = o.v.b + k;
  return o;
}
V VSPrev(uint id : SV_VertexID) {
  V o = VSObj(id);
  o.b.z = mul(float4(0, 0, 0, 1), prevViewProj).w * 1e-6;
  return o;
}
V VSFull(uint id : SV_VertexID) {
  V o; float2 uv = float2((id << 1) & 2, id & 2);
  o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 1, 1);
  o.a = float4(uv * viewportScale, sunScreenPos.z, 0);
  o.b = 0;
  return o;
}
V VSPlain(uint id : SV_VertexID) {
  V o; float2 uv = float2((id << 1) & 2, id & 2);
  o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 1, 1);
  o.a = float4(uv * viewportScale, 0, 0);
  o.b = 0;
  return o;
}
// The game's quad that lays the clouds over the pass's targets.
struct O { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
O VSOver(uint id : SV_VertexID) {
  O o; float2 uv = float2((id << 1) & 2, id & 2);
  o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
  o.uv = uv * screenSpaceDimensions.xy;
  return o;
}
struct G { float4 color : SV_Target0; float4 normal : SV_Target1; float lin : SV_Target2; };
float4 Grid(float2 uv) { float2 g = step(0.5, frac(uv * 6)); return float4(g, frac(g.x + g.y) * 0.5, 1); }
G PSObj(V i) {
  G o; o.color = saturate(Grid(i.b.xy) * tint);
  o.normal = float4(normalize(cross(ddx(i.a.xyz), ddy(i.a.xyz))) * 0.5 + 0.5, 1);
  o.lin = i.a.z / 200;
  return o;
}
G PSCam(V i) {
  G o; float3 v = normalize(i.a.xyz);
  o.color = float4(saturate(mul(v, (float3x3)view) * 0.5 + 0.5), 1);
  o.normal = float4(frac(worldCameraPos * 0.01), 1);
  o.lin = length(i.a.xyz) / 200;
  return o;
}
G PSTrack(V i) {
  G o; float4 m = GLOBAL_liveTrackTextureMap_tex.Sample(smp, i.pos.xy * screenSpaceDimensions.zw);
  o.color = m; o.normal = float4(m.xyz, 1); o.lin = i.a.z / 200;
  return o;
}
G PSSky(V i) { G o; o.color = float4(0.2, 0.4, 0.6, 1); o.normal = 0.5; o.lin = 1; return o; }
G PSNew(V i) { G o = PSObj(i); o.color.x = 1 - o.color.x; return o; }
float4 PSLt(V i) : SV_Target { return float4(Grid(i.b.xy * 2).xy, i.b.z, 1); }
float4 PSLtLast(V i) : SV_Target {
  int3 p = int3(i.pos.xy, 0); float4 s = 0;
  for (int x = -1; x <= 1; ++x) s += maskTextureMap_tex.Load(p + int3(x, 0, 0));
  return float4(inputTextureMap_tex.Load(p).xy, s.x / 3, 1);
}
float4 PSFwd(V i) : SV_Target {
  float4 g = globalTexture0.Load(int3(i.pos.xy, 0)), m = GLOBAL_liveTrackTextureMap_tex.Sample(smp, i.pos.xy * screenSpaceDimensions.zw);
  float ao = globalTexture3.Sample(smp, i.pos.xy * screenSpaceDimensions.zw);
  return float4((g.xyz * 0.5 + m.xyz * 0.2 + globalTexture4.Load(int3(i.pos.xy, 0)).xyz * 0.3) * (0.5 + 0.5 * ao), 1);
}
// The car paint: the reflected direction in view space onto the image of the eye's scene, as the game's.
float4 PSPaint(V i) : SV_Target {
  float3 n = normalize(cross(ddx(i.a.xyz), ddy(i.a.xyz)));
  float2 uv = min(n.xy * bonnetReflectionAndClamp.xy + 0.5, bonnetReflectionAndClamp.zw);
  return float4(PSFwd(i).xyz * 0.5 + motionBlurMap_tex.SampleLevel(smp, uv, 0).xyz * 0.5, 1);
}
// A display with a sheen of the eye's camera, so it needs the patch for four views, as the game's.
float4 PSDisplay(V i) : SV_Target {
  float3 v = mul(normalize(i.a.xyz), (float3x3)viewI);
  return float4(displayTex.Sample(smp, i.b.xy).rgb * 2 * (0.8 + 0.2 * v.x), 1);
}
float4 PSGlass(V i) : SV_Target { return float4(Grid(i.b.xy * 3).xyz, 0.5); }
float PSAo(V i) : SV_Target { return 0.3 + 0.7 * saturate(globalTexture2.Load(int3(i.pos.xy * 2, 0)) * 12); }
float4 PSOver(V i) : SV_Target { return globalTexture3.Load(int3(i.pos.xy / 2, 0)); }
float4 PSLights(V i) : SV_Target {
  int3 p = int3(i.pos.xy, 0); return float4(globalTexture1.Load(p).xyz * saturate(1 - globalTexture2.Load(p) * 4), 1);
}
float4 PSGself(V i) : SV_Target { return globalTexture0.Load(int3(i.pos.xy, 0)); }
float PSSun(V i) : SV_Target {
  float z = globalTexture2.Load(int3(i.a.xy * viewportPixelDimensions.zw, 0));
  return z > 0.99 ? saturate(1 - 4 * length(i.a.xy - sunScreenPos.xy)) : 0;
}
float PSMaskObj(V i) : SV_Target { return 0.25 + 0.5 * Grid(i.b.xy).x; }
float PSRays(V i) : SV_Target {
  float s = 0; float2 uv = i.a.xy, d = (uv - sunScreenPos.xy) / 8;
  for (int k = 0; k < 8; ++k) { s += sunlightMaskMap_tex.SampleLevel(smp, uv, 0); uv -= d; }
  return s / 8;
}
)";

using D4 = double[4][4];
struct M4 {
    D4 m = {};
};
M4 Mul(const M4& a, const M4& b) {
    M4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) r.m[i][j] += a.m[i][k] * b.m[k][j];
    return r;
}
M4 Rot(double yaw, double pitch, double roll) {
    const double cy = cos(yaw), sy = sin(yaw), cp = cos(pitch), sp = sin(pitch), cr = cos(roll), sr = sin(roll);
    const M4 y{{{cy, 0, -sy, 0}, {0, 1, 0, 0}, {sy, 0, cy, 0}, {0, 0, 0, 1}}};
    const M4 x{{{1, 0, 0, 0}, {0, cp, sp, 0}, {0, -sp, cp, 0}, {0, 0, 0, 1}}};
    const M4 z{{{cr, sr, 0, 0}, {-sr, cr, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}};
    return Mul(Mul(z, x), y);
}
M4 Rigid(const M4& a) {  // the inverse
    M4 r;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) r.m[i][j] = a.m[j][i];
    for (int j = 0; j < 3; ++j)
        for (int k = 0; k < 3; ++k) r.m[3][j] -= a.m[3][k] * a.m[j][k];
    r.m[3][3] = 1;
    return r;
}
M4 Rounded(const M4& a) {
    M4 r;
    for (int i = 0; i < 16; ++i) r.m[i / 4][i % 4] = (float)a.m[i / 4][i % 4];
    return r;
}
void Store(const M4& a, float* f) {
    for (int i = 0; i < 16; ++i) f[i] = (float)a.m[i / 4][i % 4];
}

const float kJitter[2] = {0.4f, -0.3f};  // the engine's offset: NDC = offset / the target's size
bool JitterOf(float out[2]) {
    memcpy(out, kJitter, sizeof(kJitter));
    return true;
}

ComPtr<ID3D11Device> g_dev;
ComPtr<ID3D11DeviceContext> g_ctx;
ComPtr<ID3D11DeviceContext1> g_c1;

struct Tex {
    ComPtr<ID3D11Texture2D> t;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11DepthStencilView> dsv;
};
bool Make(Tex& x, UINT w, UINT h, DXGI_FORMAT f, UINT slices = 1) {
    const bool depth = f == DXGI_FORMAT_R32_TYPELESS || f == DXGI_FORMAT_R16_TYPELESS;
    x = Tex{};
    CD3D11_TEXTURE2D_DESC d(f, w, h, slices, 1,
                            depth ? D3D11_BIND_DEPTH_STENCIL | (slices > 1 ? D3D11_BIND_SHADER_RESOURCE : 0)
                                  : D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &x.t))) return false;
    // As the engine's own views: of an array they see slice 0.
    if (depth) {
        const CD3D11_DEPTH_STENCIL_VIEW_DESC v(D3D11_DSV_DIMENSION_TEXTURE2D,
                                               f == DXGI_FORMAT_R16_TYPELESS ? DXGI_FORMAT_D16_UNORM : DXGI_FORMAT_D32_FLOAT);
        return SUCCEEDED(g_dev->CreateDepthStencilView(x.t.Get(), &v, &x.dsv));
    }
    const CD3D11_RENDER_TARGET_VIEW_DESC r(D3D11_RTV_DIMENSION_TEXTURE2D, f);
    const CD3D11_SHADER_RESOURCE_VIEW_DESC s(D3D11_SRV_DIMENSION_TEXTURE2D, f, 0, 1);
    return SUCCEEDED(g_dev->CreateRenderTargetView(x.t.Get(), &r, &x.rtv)) &&
           SUCCEEDED(g_dev->CreateShaderResourceView(x.t.Get(), &s, &x.srv));
}

constexpr UINT kSamples = 4;
// The views of a multisampled array of four slices: as the engine's own, which see slice 0, or of another slice.
bool MsViews(Tex& x, DXGI_FORMAT f, UINT slice) {
    if (f == DXGI_FORMAT_R32_TYPELESS) {
        D3D11_DEPTH_STENCIL_VIEW_DESC v{DXGI_FORMAT_D32_FLOAT, D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY};
        v.Texture2DMSArray = {slice, 1};
        if (!slice) v.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
        return SUCCEEDED(g_dev->CreateDepthStencilView(x.t.Get(), &v, x.dsv.ReleaseAndGetAddressOf()));
    }
    D3D11_RENDER_TARGET_VIEW_DESC v{f, D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY};
    v.Texture2DMSArray = {slice, 1};
    if (!slice) v.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
    return SUCCEEDED(g_dev->CreateRenderTargetView(x.t.Get(), &v, x.rtv.ReleaseAndGetAddressOf()));
}
bool MakeMs(Tex& x, UINT w, UINT h, DXGI_FORMAT f) {
    x = Tex{};
    const UINT bind = f == DXGI_FORMAT_R32_TYPELESS ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET;
    const CD3D11_TEXTURE2D_DESC d(f, w, h, 4, 1, bind | D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, kSamples);
    return SUCCEEDED(g_dev->CreateTexture2D(&d, nullptr, &x.t)) && MsViews(x, f, 0);
}

enum { Color, Normal, Lin, Depth, LtA, LtB, LtMap, LtDepth, Mask, Rays, Fwd, Half, Ao, Lit, FwdMs, DepthMs, kTex };  // the last two: World::ms
constexpr DXGI_FORMAT kFormat[kTex] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R32_FLOAT,
                                       DXGI_FORMAT_R32_TYPELESS,   DXGI_FORMAT_R8G8B8A8_UNORM,     DXGI_FORMAT_R8G8B8A8_UNORM,
                                       DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16_TYPELESS,       DXGI_FORMAT_R16_FLOAT,
                                       DXGI_FORMAT_R16_FLOAT,      DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM,
                                       DXGI_FORMAT_R16_FLOAT,      DXGI_FORMAT_R8G8B8A8_UNORM,     DXGI_FORMAT_R16G16B16A16_FLOAT,
                                       DXGI_FORMAT_R32_TYPELESS};
const char* const kTexName[kTex] = {"color", "normal", "linear depth", "depth", "", "", "live track map", "", "mask", "rays", "forward", "clouds", "occlusion", "lights", "", ""};
struct Set {
    Tex x[kTex];
    UINT w = 0, h = 0, lw = 0, lh = 0;
    Tex cap[2];  // the outer eyes' images for the bonnet reflection (the engine's textures only)
    bool Make(UINT w_, UINT h_, UINT lw_, UINT lh_, UINT slices = 1) {
        w = w_, h = h_, lw = lw_, lh = lh_;
        bool ok = true;
        for (int e = 0; e < 2; ++e) {  // what CCaptureBonnetReflection would leave: another picture for each eye
            ok = ok && ::Make(cap[e], w, h, DXGI_FORMAT_R8G8B8A8_UNORM);
            std::vector<uint32_t> px((size_t)w * h);
            for (UINT y = 0; y < h; ++y)
                for (UINT q = 0; q < w; ++q) px[(size_t)y * w + q] = 0xFF000000u | (q * 255 / w) << (e ? 16 : 0) | (y * 255 / h) << 8;
            if (ok) g_ctx->UpdateSubresource(cap[e].t.Get(), 0, nullptr, px.data(), w * 4, 0);
        }
        for (int k = 0; k < FwdMs; ++k) {
            const bool lt = k >= LtA && k <= LtDepth;
            const UINT part = k == Mask || k == Rays ? 4 : k == Half || k == Ao ? 2 : 1;
            ok = ok && ::Make(x[k], (lt ? lw : w) / part, (lt ? lh : h) / part, kFormat[k], k >= Mask ? 1 : slices);
        }
        return ok;
    }
    ID3D11Texture2D* Of(const Set& from, ID3D11Resource* r) const {
        for (int k = 0; k < kTex; ++k)
            if (r && from.x[k].t.Get() == r) return x[k].t.Get();
        return nullptr;
    }
};

// ---------------------------------------------------------------- the fake clones module

enum class Kind { Plain, Arrays, Sr };
struct World {
    Kind kind = Kind::Plain;
    bool ms = false;     // Arrays: the forward pass's color and depth are multisampled, focus's clones slices of them
    Set game, focus[2];  // the engine's targets, each focus eye's clones
    Set outer;           // Sr: outer's clones
    Set right;           // outer R's own copies: slice 2 of the arrays, else textures of their own
    bool want[kTex] = {}, have[kTex] = {};  // asked for, made at the next frame start
    UINT ow = 0, oh = 0, fw = 0, fh = 0;
    // Sr: focus R's own live track targets. Until they are asked for (made at the next frame start) both focus eyes share focus
    // L's. mapSlices: focus's are slices of the game's arrays, as the live track pass of a game that began with DLAA leaves them,
    // and focus's scene clones of the G-buffer's colors are slices 1 and 2 of arrays of three.
    bool mapSlices = false, twinWant[kTex] = {}, twin[kTex] = {};
    Tex ownR[kTex];
    const Set& Shared() const { return kind == Kind::Sr ? outer : game; }
    const Set& Out() const;
};
World* g_w = nullptr;
bool g_rightIn = false;  // clones::SetRight
Set g_mixed;             // what the engine's views reach then
const Set& World::Out() const { return g_rightIn ? g_mixed : Shared(); }
std::vector<ID3D11Resource*> g_wanted;

ID3D11Resource* Original(ID3D11Resource* r) {
    for (int k = 0; k < kTex; ++k)
        if (g_w->right.x[k].t.Get() == r) r = g_w->Shared().x[k].t.Get();
    if (g_w->kind == Kind::Sr)
        if (ID3D11Texture2D* t = g_w->game.Of(g_w->outer, r)) return t;
    return r;
}
bool IsArray(ID3D11Resource* r);
int SharedIndex(ID3D11Resource* r) {
    for (int k = 0; k < kTex; ++k)
        if (g_w->Shared().x[k].t.Get() == r) return k;
    return -1;
}
bool WantRight(ID3D11Resource* r) {
    const int k = SharedIndex(r);
    if (k >= 0) g_w->want[k] = true;
    return k >= 0;
}
ID3D11Texture2D* RightOf(ID3D11Resource* r, UINT* slice) {
    const int k = SharedIndex(r);
    if (slice) *slice = 0;
    if (k < 0 || !g_w->have[k]) return nullptr;
    if (slice) *slice = IsArray(r) ? 2 : 0;
    return g_w->right.x[k].t.Get();
}
void SetRight(bool on) {
    g_rightIn = false;
    if (!on) return;
    g_mixed = g_w->Shared();
    for (int k = 0; k < kTex; ++k)
        if (g_w->have[k]) g_mixed.x[k] = g_w->right.x[k];
    g_rightIn = true;
}
int MapIndex(ID3D11Resource* r) {  // of the game's live track colors, -1: none of them
    for (int k = LtA; k <= LtMap; ++k)
        if (r && g_w->game.x[k].t.Get() == r) return k;
    return -1;
}
int SceneIndex(ID3D11Resource* r) {  // of the G-buffer's colors whose focus scene clone is an array, -1: none of them
    r = Original(r);
    for (int k = Color; k <= Lin && g_w->mapSlices; ++k)
        if (r && g_w->game.x[k].t.Get() == r) return k;
    return -1;
}
bool IsArray(ID3D11Resource* r) {
    if (g_w->mapSlices && MapIndex(r) >= 0) return true;
    if (g_w->kind != Kind::Arrays) return false;
    for (int k = 0; k < kTex; ++k)
        if ((k <= LtDepth || k >= FwdMs) && g_w->game.x[k].t.Get() == r) return r != nullptr;
    return false;
}
bool IsMs(ID3D11Resource* r) { return r && (g_w->game.x[FwdMs].t.Get() == r || g_w->game.x[DepthMs].t.Get() == r); }
bool IsLt(ID3D11Resource* r) {
    for (int k = LtA; k <= LtDepth; ++k)
        if (g_w->game.x[k].t.Get() == r) return true;
    return false;
}
bool IsScratch(ID3D11Resource* r) { return IsArray(r) && !IsLt(r) && !IsMs(r); }
int Slice(ID3D11Resource* r, int eye, uint32_t* w, uint32_t* h) {
    if (g_w->kind == Kind::Sr) {  // of focus's scene clones
        const int k = SceneIndex(r);
        if (k < 0) return 0;
        if (w) *w = g_w->fw;
        if (h) *h = g_w->fh;
        return 1 + eye;
    }
    if (!IsArray(r) || IsScratch(r)) return 0;
    if (w) *w = IsMs(r) ? g_w->fw : g_w->game.lw;
    if (h) *h = IsMs(r) ? g_w->fh : g_w->game.lh;
    return eye == 1 ? 3 : 1;
}
int ViewSlice(ID3D11Resource* r, int eye, uint32_t* w, uint32_t* h) {
    if (g_w->kind != Kind::Sr) return Slice(r, eye, w, h);
    const int k = MapIndex(Original(r));
    return !g_w->mapSlices || k < 0 ? 0 : eye == 1 && g_w->twin[k] ? 3 : 1;
}
bool ViewTwin(ID3D11Resource* r) {
    const int k = g_w->kind == Kind::Sr ? MapIndex(r) : -1;
    if (k < 0 || g_w->twin[k]) return true;
    g_w->twinWant[k] = true;
    return false;
}
void MapsOfR(World& w, bool drop) {
    for (int k = LtA; k <= LtMap && w.kind == Kind::Sr; ++k) {
        w.twin[k] = !drop && (w.twin[k] || w.twinWant[k]);
        w.twinWant[k] = false;
        w.focus[1].x[k] = w.twin[k] ? w.ownR[k] : w.focus[0].x[k];
    }
}
ID3D11Texture2D* CloneOf(ID3D11Resource* r) {
    r = Original(r);
    if (g_w->kind != Kind::Sr && Slice(r, 0, nullptr, nullptr)) return static_cast<ID3D11Texture2D*>(r);
    return g_w->focus[qvfr::clones::FocusEye()].Of(g_w->game, r);
}
void Want(ID3D11Resource* r, bool) { g_wanted.push_back(r); }
void WantArray(ID3D11Resource*, UINT, bool) {}

// ---------------------------------------------------------------- the frame

struct Eye {
    M4 view, viewI, proj;  // proj without the jitter
};
struct Object {
    M4 world;
    float tint[4] = {1, 1, 1, 1};
};
constexpr int kObjects = 9;  // 6 and 7 only transparent, 8 the display
constexpr UINT kRing = 512 * 1024, kWindow = 1024;
struct Frame {
    Eye eye[2];
    Object obj[kObjects];
    double window[2][4];  // sx, ox, sy, oy
    std::vector<uint8_t> bytes = std::vector<uint8_t>(kRing);
    UINT camera[2][5] = {}, focusCam[2] = {}, object[2][kObjects][3] = {}, global[2][kObjects + 1] = {}, stale = 0;
    ComPtr<ID3D11Buffer> ring;
};
Frame g_f;
enum { CamMain, CamMask, CamLt, kCams };

float* At(UINT at) { return reinterpret_cast<float*>(g_f.bytes.data() + at); }

M4 Jittered(M4 p, UINT w, UINT h) {
    p.m[2][0] += kJitter[0] / w;
    p.m[2][1] += kJitter[1] / h;
    return p;
}
M4 Windowed(const M4& p, const double (&k)[4]) {
    M4 r = p;
    for (int i = 0; i < 4; ++i) {
        r.m[i][0] = k[0] * p.m[i][0] + k[1] * p.m[i][3];
        r.m[i][1] = k[2] * p.m[i][1] + k[3] * p.m[i][3];
    }
    return r;
}

void PutCamera(UINT at, const Eye& e, const M4& proj, UINT w, UINT h, UINT fullW, UINT fullH, UINT jw) {
    float* f = At(at);
    const M4 p = Rounded(proj);
    Store(e.view, f);
    Store(e.viewI, f + 16);
    Store(p, f + 32);
    const M4 vp = Mul(e.view, p);
    Store(vp, f + 48);
    M4 pi;
    const auto& m = p.m;
    pi.m[0][0] = 1 / m[0][0];
    pi.m[1][1] = 1 / m[1][1];
    pi.m[2][3] = 1 / m[3][2];
    pi.m[3][0] = -m[2][0] / m[0][0];
    pi.m[3][1] = -m[2][1] / m[1][1];
    pi.m[3][2] = 1;
    pi.m[3][3] = -m[2][2] / m[3][2];
    Store(Mul(pi, e.viewI), f + 64);
    const float screen[4] = {1, 1, 1.0f / w, 1.0f / h}, vpd[4] = {(float)w, (float)h, (float)fullW, (float)fullH};
    memcpy(f + 96, screen, 16);
    memcpy(f + 116, vpd, 16);
    for (int j = 0; j < 3; ++j) f[184 + j] = (float)e.viewI.m[3][j];
    const float paint[4] = {0.45f, 0.45f, 0.98f, 0.98f};
    memcpy(f + 172, paint, 16);
    f[236] = kJitter[0] / jw;
    f[237] = kJitter[1] / h;
}

// The scene at a cockpit's distances, and the engine's rounding of the right eye's object matrices (metres): the world positions
// are far from the origin, so each object is moved a little in every eye.
double g_nearScene = 1, g_eyeError = 0;
void MakeFrame(const World& w, double cant) {
    Frame& f = g_f;
    UINT at = kWindow;  // the start stays zero
    auto take = [&](UINT bytes) {
        const UINT r = at;
        at += (bytes + 255) & ~255u;
        return r;
    };
    M4 head = Rot(0.7, -0.12, 0.05);
    head.m[3][0] = -393.061, head.m[3][1] = 12.43, head.m[3][2] = 268.3;
    for (int e = 0; e < 2; ++e) {
        M4 eye = Rot(e ? cant : -cant, 0, 0);
        eye.m[3][0] = e ? 0.03025 : -0.03025;
        f.eye[e].viewI = Rounded(Mul(eye, head));
        f.eye[e].view = Rounded(Rigid(Mul(eye, head)));
        f.eye[e].proj = M4{{{0.8054, 0, 0, 0}, {0, 0.9651, 0, 0}, {e ? -0.0891 : 0.0892, 0.021, 1.0002, 1}, {0, 0, -0.100020002, 0}}};
        const double x0 = e ? -0.55 : -0.35, x1 = x0 + 0.8, y0 = -0.35, y1 = 0.45;
        const double k[4] = {2 / (x1 - x0), -(x1 + x0) / (x1 - x0), 2 / (y1 - y0), -(y1 + y0) / (y1 - y0)};
        memcpy(f.window[e], k, sizeof(k));
    }
    // Local axes: x right, y up, z towards the viewer; the objects stand before the head.
    const double place[kObjects][7] = {{-0.6, 0.2, 2.2, 0.5, 0.3, 0.2, 0},  {0.7, -0.1, 3.0, 0.8, -0.4, 0.1, 0.2}, {0.1, -0.5, 1.4, 0.35, 0.2, -0.5, 0.1},
                                       {0.0, -1.2, 6.0, 5.0, 0.0, 1.3, 0},  {-1.5, 0.8, 8.0, 1.5, 0.5, 0.1, 0.4},  {1.8, 1.0, 40, 9.0, 0.1, 0.0, 0.1},
                                       {-0.2, 0.3, 1.8, 0.5, -0.3, 0.4, 0.3}, {0.9, -0.4, 5.0, 1.2, 0.3, -0.2, 0.5},
                                       {0.1, 0.05, 0.9, 0.18, 0.3, 0.1, 0.05}};
    for (int k = 0; k < kObjects; ++k) {
        M4 o = Rot(place[k][4], place[k][5], place[k][6]);
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) o.m[i][j] *= place[k][3] * g_nearScene;
        for (int j = 0; j < 3; ++j) o.m[3][j] = place[k][j] * g_nearScene;
        f.obj[k].world = Rounded(Mul(o, head));
        const float tint[4] = {0.4f + 0.1f * k, 1.0f - 0.1f * k, 0.8f, 1};
        memcpy(f.obj[k].tint, tint, sizeof(tint));
    }
    for (int e = 0; e < 2; ++e) {
        const Eye& eye = f.eye[e];
        const UINT size[kCams][2] = {{w.ow, w.oh}, {w.ow / 4, w.oh / 4}, {w.Out().lw, w.Out().lh}};
        for (int k = 0; k < kCams; ++k) {
            f.camera[e][k] = take(kWindow);
            PutCamera(f.camera[e][k], eye, Jittered(eye.proj, size[k][0], size[k][1]), size[k][0], size[k][1],
                      k == CamMask ? w.ow : size[k][0], k == CamMask ? w.oh : size[k][1], size[k][0]);
        }
        // Focus's own live track map (the early run): at the game's size.
        const M4 fp = Jittered(Windowed(eye.proj, f.window[e]), w.focus[e].lw, w.focus[e].lh);
        f.focusCam[e] = take(kWindow);
        PutCamera(f.focusCam[e], eye, fp, w.focus[e].lw, w.focus[e].lh, w.focus[e].lw, w.focus[e].lh, w.focus[e].lw);
        for (int k = 0; k < kObjects; ++k) {
            const M4 proj[3] = {Rounded(Jittered(eye.proj, w.ow, w.oh)), Rounded(Jittered(eye.proj, w.Out().lw, w.Out().lh)), Rounded(fp)};
            for (int c = 0; c < 3; ++c) {
                f.object[e][k][c] = take(512);
                float* o = At(f.object[e][k][c]);
                M4 wv = Mul(f.obj[k].world, eye.view);
                for (int j = 0; j < 3 && e; ++j) wv.m[3][j] += g_eyeError * (((k + j) % 3 == 1) ? -0.6 : 1);
                Store(Mul(wv, proj[c]), o);
                Store(f.obj[k].world, o + 20);
                Store(wv, o + 36);
            }
            f.global[e][k] = take(256);
            memcpy(At(f.global[e][k]) + 4, f.obj[k].tint, 16);
        }
        // The sun, a direction: its place on the eye's screen.
        const double dir[3] = {0.25, 0.3, 1};
        double d[3] = {};
        for (int j = 0; j < 3; ++j)
            for (int i = 0; i < 3; ++i)
                for (int q = 0; q < 3; ++q) d[j] += dir[i] * head.m[i][q] * eye.view.m[q][j];
        const double x = eye.proj.m[0][0] * d[0] / d[2] + eye.proj.m[2][0], y = eye.proj.m[1][1] * d[1] / d[2] + eye.proj.m[2][1];
        f.global[e][kObjects] = take(256);
        float* g = At(f.global[e][kObjects]);
        const float sun[4] = {(float)((x + 1) / 2), (float)((1 - y) / 2), 1, 0}, scale[2] = {1, 1};
        memcpy(g, sun, 16);
        memcpy(g + 8, scale, 8);
    }
    // Another camera's window, left in slot 12 for the shaders that do not read it.
    f.stale = take(kWindow);
    Eye other = f.eye[0];
    other.view = Rounded(Mul(Rot(2.0, 0.5, 0), other.view));
    PutCamera(f.stale, other, other.proj, 32, 32, 32, 32, 32);
    if (!f.ring) {
        const CD3D11_BUFFER_DESC d(kRing, D3D11_BIND_CONSTANT_BUFFER);
        g_dev->CreateBuffer(&d, nullptr, &f.ring);
    }
    g_ctx->UpdateSubresource(f.ring.Get(), 0, nullptr, f.bytes.data(), 0, 0);
}

struct Shaders {
    ComPtr<ID3D11VertexShader> obj, cam, inst, prev, full, plain, overVs, wide;
    Tex screen2;
    ComPtr<ID3D11PixelShader> gObj, gCam, gTrack, gSky, gNew, lt, ltLast, sun, maskObj, rays, fwd, fwdSun, camVel, objVel, gSelf, ao, over, lights, paint, clouds, glass, display;
    Tex screen;  // a cockpit display's texture
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11Buffer> places, index;
    ComPtr<ID3D11SamplerState> smp;
    ComPtr<ID3D11DepthStencilState> less, off;
    ComPtr<ID3D11RasterizerState> rs;
    ComPtr<ID3D11BlendState> add, mul, alpha;
    ComPtr<ID3D11DepthStencilState> test;  // as less, without writing
};
Shaders g_s;

// What a frame does besides its normal draws.
struct Extra {
    bool refusedG = false, refusedLt = false, refusedTail = false, newShader = false, clouds = true;
    bool wideVs = false;              // the forward pass's last draw has a vertex shader with none for Multi-View Rendering
    bool selfRead = false;            // the G-buffer pass: a pixel shader that reads globalTexture0
    bool refusedFwd = false, refusedHalf = false;  // the forward pass: its last draw, the one into the target of half the size
    bool litDepth = false;                         // the lights write the G-buffer's depth
    bool effect = false;                           // the forward pass's last draw has the pixel shader of the sun's rays
    bool displays = false;  // displays, two textures and one of them blended, in the middle of the forward pass, draws in between
    bool display = false;                          // the forward pass draws a cockpit display last
    bool velocity = false;  // CForwardRender: the camera's motion before the transparent objects, the objects' own after them
    bool maskClears = false;  // the tail: a mask cleared while another one or none is bound, then drawn over again
    bool ltBind = false, ltDraw = false;  // the live track pass: a target of half the size bound, and drawn into
};
Extra g_extra;
bool g_wrongCamera = false;  // the right eye's forward pass draws with the left eye's

void Window(bool pixel, UINT slot, UINT at, UINT bytes) {
    const UINT first = at / 16, num = (bytes + 255) / 256 * 16;
    if (pixel)
        g_c1->PSSetConstantBuffers1(slot, 1, g_f.ring.GetAddressOf(), &first, &num);
    else
        g_c1->VSSetConstantBuffers1(slot, 1, g_f.ring.GetAddressOf(), &first, &num);
}
void Shade(ID3D11VertexShader* vs, ID3D11PixelShader* ps) {
    g_ctx->VSSetShader(vs, nullptr, 0);
    g_ctx->PSSetShader(ps, nullptr, 0);
}
void Viewport(UINT w, UINT h) {
    const D3D11_VIEWPORT v{0, 0, (float)w, (float)h, 0, 1};
    g_ctx->RSSetViewports(1, &v);
}

// The scene's draws into the bound G-buffer.
void DrawScene(int e, const Set& s, bool second) {
    Frame& f = g_f;
    Shaders& k = g_s;
    ID3D11DeviceContext* c = g_ctx.Get();
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->IASetInputLayout(nullptr);
    c->RSSetState(k.rs.Get());
    c->OMSetBlendState(nullptr, nullptr, ~0u);
    c->OMSetDepthStencilState(k.less.Get(), 0);
    c->PSSetSamplers(0, 1, k.smp.GetAddressOf());
    const UINT cam = f.camera[e][CamMain], kVerts = 12 * 12 * 6;
    auto object = [&](int o) {
        Window(false, 13, f.object[e][o][0], 464);
        Window(true, 0, f.global[e][o], 256);
    };
    if (!second) {
        Window(false, 12, f.stale, 976);  // as another pass left them
        Window(true, 12, f.stale, 976);
        Window(false, 0, f.global[e][kObjects], 256);
        Shade(k.plain.Get(), k.gSky.Get());
        c->Draw(3, 0);
        object(0);  // reads no camera: the stale windows stay
        Shade(k.obj.Get(), k.gObj.Get());
        c->Draw(kVerts, 0);
        object(1);
        Window(false, 12, cam, 976);
        Window(true, 12, cam, 976);
        Shade(k.cam.Get(), k.gCam.Get());
        c->DrawIndexed(kVerts, 0, 0);
        return;
    }
    object(3);
    Shade(k.obj.Get(), k.gTrack.Get());
    Window(true, 12, cam, 976);
    c->PSSetShaderResources(3, 1, s.x[LtMap].srv.GetAddressOf());
    c->Draw(kVerts, 0);
    object(4);
    Shade(k.cam.Get(), k.gObj.Get());
    c->Draw(kVerts, 0);
    const UINT stride = 16, offset = 0;
    c->IASetInputLayout(k.layout.Get());
    c->IASetVertexBuffers(0, 1, k.places.GetAddressOf(), &stride, &offset);
    object(2);
    Shade(k.inst.Get(), k.gObj.Get());
    c->DrawInstanced(kVerts, 2, 0, 1);
    c->DrawIndexedInstanced(kVerts, 1, 0, 0, 0);
    c->IASetInputLayout(nullptr);
    if (g_extra.refusedG || g_extra.newShader) {
        object(5);
        Shade(g_extra.refusedG ? k.prev.Get() : k.obj.Get(), g_extra.newShader ? k.gNew.Get() : k.gObj.Get());
        c->Draw(kVerts, 0);
    }
    if (g_extra.selfRead) {
        object(5);
        Shade(k.obj.Get(), k.gSelf.Get());
        c->PSSetShaderResources(6, 1, s.x[LtMap].srv.GetAddressOf());
        c->Draw(kVerts, 0);
        ID3D11ShaderResourceView* none = nullptr;
        c->PSSetShaderResources(6, 1, &none);
    }
    object(5);
    Shade(k.obj.Get(), k.gCam.Get());
    c->DrawIndexed(kVerts, 0, 0);
    ID3D11ShaderResourceView* none = nullptr;
    c->PSSetShaderResources(3, 1, &none);
}

void DrawTail(int e, const Set& s) {
    Frame& f = g_f;
    Shaders& k = g_s;
    ID3D11DeviceContext* c = g_ctx.Get();
    ID3D11ShaderResourceView* none[2] = {};
    c->OMSetRenderTargets(1, s.x[Mask].rtv.GetAddressOf(), nullptr);
    Viewport(s.w / 4, s.h / 4);
    c->OMSetDepthStencilState(k.off.Get(), 0);
    Window(false, 0, f.global[e][kObjects], 256);
    Window(true, 0, f.global[e][kObjects], 256);
    Window(true, 12, f.camera[e][CamMask], 976);
    c->PSSetShaderResources(0, 1, s.x[Lin].srv.GetAddressOf());
    Shade(k.full.Get(), k.sun.Get());
    c->Draw(3, 0);
    // Objects over the mask with the mask's camera.
    c->OMSetBlendState(k.add.Get(), nullptr, ~0u);
    for (const int o : {2, 0}) {
        Window(false, 13, f.object[e][o][0], 464);
        Window(false, 12, f.camera[e][CamMask], 976);
        Shade(o ? k.cam.Get() : g_extra.refusedTail ? k.prev.Get() : k.cam.Get(), k.maskObj.Get());
        c->Draw(12 * 12 * 6, 0);
    }
    c->OMSetBlendState(nullptr, nullptr, ~0u);
    c->PSSetShaderResources(0, 2, none);
    c->OMSetRenderTargets(0, nullptr, nullptr);
    c->OMSetRenderTargets(1, s.x[Rays].rtv.GetAddressOf(), nullptr);
    c->PSSetShaderResources(1, 1, s.x[Mask].srv.GetAddressOf());
    Shade(k.full.Get(), k.rays.Get());
    c->Draw(3, 0);
    c->PSSetShaderResources(0, 2, none);
    if (g_extra.maskClears) {
        const float low[4] = {0.125f, 0, 0, 0}, high[4] = {0.75f, 0, 0, 0};
        const auto over = [&](int mask) {
            c->OMSetRenderTargets(1, s.x[mask].rtv.GetAddressOf(), nullptr);
            c->OMSetBlendState(k.add.Get(), nullptr, ~0u);
            Window(false, 13, f.object[e][2][0], 464);
            Window(false, 12, f.camera[e][CamMask], 976);
            Shade(k.cam.Get(), k.maskObj.Get());
            c->Draw(12 * 12 * 6, 0);
            c->OMSetBlendState(nullptr, nullptr, ~0u);
        };
        c->ClearRenderTargetView(s.x[Mask].rtv.Get(), low);  // the rays are bound
        over(Mask);
        c->OMSetRenderTargets(0, nullptr, nullptr);
        c->ClearRenderTargetView(s.x[Rays].rtv.Get(), high);
        over(Rays);
        c->ClearRenderTargetView(s.x[Mask].rtv.Get(), high);  // and not bound again
    }
    c->OMSetRenderTargets(0, nullptr, nullptr);
}

void BindG(const Set& s) {
    ID3D11RenderTargetView* rt[3] = {s.x[Color].rtv.Get(), s.x[Normal].rtv.Get(), s.x[Lin].rtv.Get()};
    g_ctx->OMSetRenderTargets(3, rt, s.x[Depth].dsv.Get());
}

// The live track pass into set `s`: `cam`, `o` the camera and the object constants to draw with.
void DrawLt(int e, const Set& s, UINT cam, int o) {
    Frame& f = g_f;
    Shaders& k = g_s;
    ID3D11DeviceContext* c = g_ctx.Get();
    const float zero[4] = {}, half[4] = {0, 0, 0.5f, 1};
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->IASetInputLayout(nullptr);
    c->RSSetState(k.rs.Get());
    c->OMSetBlendState(nullptr, nullptr, ~0u);
    c->OMSetDepthStencilState(k.less.Get(), 0);
    c->OMSetRenderTargets(1, s.x[LtA].rtv.GetAddressOf(), s.x[LtDepth].dsv.Get());
    c->ClearRenderTargetView(s.x[LtA].rtv.Get(), half);
    c->ClearDepthStencilView(s.x[LtDepth].dsv.Get(), D3D11_CLEAR_DEPTH, 1, 0);
    Viewport(s.lw, s.lh);
    for (const int obj : {3, 1}) {
        Window(false, 13, f.object[e][obj][o], 464);
        Window(false, 12, cam, 976);
        Shade(k.cam.Get(), k.lt.Get());
        c->Draw(12 * 12 * 6, 0);
    }
    c->OMSetRenderTargets(0, nullptr, nullptr);
    if (g_extra.ltBind || g_extra.ltDraw) {
        c->ClearRenderTargetView(s.x[Half].rtv.Get(), zero);
        c->OMSetRenderTargets(1, s.x[Half].rtv.GetAddressOf(), nullptr);
        Viewport(s.w / 2, s.h / 2);
        if (g_extra.ltDraw) c->Draw(12 * 12 * 6, 0);
        c->OMSetRenderTargets(0, nullptr, nullptr);
        Viewport(s.lw, s.lh);
    }
    c->OMSetRenderTargets(1, s.x[LtB].rtv.GetAddressOf(), s.x[LtDepth].dsv.Get());
    c->ClearRenderTargetView(s.x[LtB].rtv.Get(), zero);
    Window(false, 13, f.object[e][3][o], 464);
    Shade(g_extra.refusedLt ? k.prev.Get() : k.obj.Get(), k.lt.Get());
    c->Draw(12 * 12 * 6, 0);
    c->OMSetRenderTargets(0, nullptr, nullptr);
    c->OMSetRenderTargets(1, s.x[LtMap].rtv.GetAddressOf(), nullptr);
    c->OMSetDepthStencilState(k.off.Get(), 0);
    ID3D11ShaderResourceView *in[2] = {s.x[LtA].srv.Get(), s.x[LtB].srv.Get()}, *none[2] = {};
    c->PSSetShaderResources(4, 2, in);
    Window(false, 0, f.global[e][kObjects], 256);
    Shade(k.plain.Get(), k.ltLast.Get());
    c->Draw(3, 0);
    c->PSSetShaderResources(4, 2, none);
    c->OMSetRenderTargets(0, nullptr, nullptr);
}

// CSSAORender and CPhase2Render on set `s`: the occlusion, over the G-buffer's color, the lights.
void DrawAo(const Set& s) {
    Shaders& k = g_s;
    ID3D11DeviceContext* c = g_ctx.Get();
    ID3D11ShaderResourceView* none = nullptr;
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->IASetInputLayout(nullptr);
    c->RSSetState(k.rs.Get());
    c->OMSetBlendState(nullptr, nullptr, ~0u);
    c->OMSetDepthStencilState(k.off.Get(), 0);
    Window(false, 0, g_f.global[0][kObjects], 256);
    c->OMSetRenderTargets(1, s.x[Ao].rtv.GetAddressOf(), nullptr);
    Viewport(s.w / 2, s.h / 2);
    c->PSSetShaderResources(0, 1, s.x[Lin].srv.GetAddressOf());
    Shade(k.plain.Get(), k.ao.Get());
    c->Draw(3, 0);
    c->PSSetShaderResources(0, 1, &none);
    c->OMSetRenderTargets(0, nullptr, nullptr);
}
void DrawLights(const Set& s) {
    Shaders& k = g_s;
    ID3D11DeviceContext* c = g_ctx.Get();
    ID3D11ShaderResourceView* none[2] = {};
    c->OMSetRenderTargets(1, s.x[Color].rtv.GetAddressOf(), s.x[Depth].dsv.Get());
    Viewport(s.w, s.h);
    c->OMSetBlendState(k.mul.Get(), nullptr, ~0u);
    c->PSSetShaderResources(7, 1, s.x[Ao].srv.GetAddressOf());
    Shade(k.plain.Get(), k.over.Get());
    if (g_extra.litDepth) c->OMSetDepthStencilState(k.less.Get(), 0);
    c->Draw(3, 0);
    if (g_extra.litDepth) c->OMSetDepthStencilState(k.off.Get(), 0);
    c->PSSetShaderResources(7, 1, none);
    c->OMSetBlendState(nullptr, nullptr, ~0u);
    c->OMSetRenderTargets(1, s.x[Lit].rtv.GetAddressOf(), nullptr);
    c->PSSetShaderResources(0, 1, s.x[Lin].srv.GetAddressOf());
    c->PSSetShaderResources(8, 1, s.x[Normal].srv.GetAddressOf());
    Shade(k.plain.Get(), k.lights.Get());
    c->Draw(3, 0);
    c->PSSetShaderResources(0, 1, none);
    c->PSSetShaderResources(8, 1, none);
    c->OMSetRenderTargets(0, nullptr, nullptr);
}

void DrawForward(int e, const Set& s) {
    const Tex &color = s.x[g_w->ms ? FwdMs : Fwd], &depth = s.x[g_w->ms ? DepthMs : Depth];
    Frame& f = g_f;
    Shaders& k = g_s;
    ID3D11DeviceContext* c = g_ctx.Get();
    const float zero[4] = {};
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->IASetInputLayout(nullptr);
    c->RSSetState(k.rs.Get());
    c->OMSetBlendState(nullptr, nullptr, ~0u);
    c->OMSetDepthStencilState(k.less.Get(), 0);
    c->PSSetSamplers(0, 1, k.smp.GetAddressOf());
    c->ClearRenderTargetView(color.rtv.Get(), zero);
    if (g_w->ms) c->ClearDepthStencilView(depth.dsv.Get(), D3D11_CLEAR_DEPTH, 1, 0);
    c->OMSetRenderTargets(1, color.rtv.GetAddressOf(), depth.dsv.Get());
    Viewport(s.w, s.h);
    c->OMSetRenderTargets(0, nullptr, nullptr);
    const UINT cam = f.camera[g_wrongCamera ? 0 : e][CamMain];
    Window(false, 12, cam, 976);
    Window(true, 12, cam, 976);
    if (g_extra.clouds) {
        c->ClearRenderTargetView(s.x[Half].rtv.Get(), zero);
        c->OMSetRenderTargets(1, s.x[Half].rtv.GetAddressOf(), nullptr);
        Viewport(s.w / 2, s.h / 2);
        Window(false, 13, f.object[e][5][0], 464);
        Shade(g_extra.refusedHalf ? k.prev.Get() : k.cam.Get(), k.lt.Get());
        c->Draw(12 * 12 * 6, 0);
        c->OMSetRenderTargets(0, nullptr, nullptr);
    }
    c->OMSetRenderTargets(1, color.rtv.GetAddressOf(), depth.dsv.Get());
    Viewport(s.w, s.h);
    if (g_extra.clouds) {  // over the scene's targets
        c->OMSetDepthStencilState(k.off.Get(), 0);
        c->PSSetShaderResources(0, 1, s.x[Half].srv.GetAddressOf());
        Shade(k.overVs.Get(), k.clouds.Get());
        c->Draw(3, 0);
        ID3D11ShaderResourceView* off = nullptr;
        c->PSSetShaderResources(0, 1, &off);
        c->OMSetDepthStencilState(k.less.Get(), 0);
    }
    c->PSSetShaderResources(10, 1, g_w->game.cap[e].srv.GetAddressOf());
    c->PSSetShaderResources(6, 1, s.x[Color].srv.GetAddressOf());
    c->PSSetShaderResources(3, 1, s.x[LtMap].srv.GetAddressOf());
    c->PSSetShaderResources(7, 1, s.x[Ao].srv.GetAddressOf());
    c->PSSetShaderResources(9, 1, s.x[Lit].srv.GetAddressOf());
    for (const int o : {0, 1, 4}) {
        Window(false, 13, f.object[e][o][0], 464);
        Shade(o == 4 && g_extra.refusedFwd ? k.prev.Get() : o == 4 && g_extra.wideVs ? k.wide.Get() : o == 1 || o == 4 ? k.cam.Get() : k.obj.Get(), o == 1 ? k.paint.Get() : o == 4 && g_extra.effect ? k.fwdSun.Get() : k.fwd.Get());
        c->Draw(12 * 12 * 6, 0);
        // The displays' shaders stay bound for the draws after them, as in the game: nothing sets them again.
        for (int i = 0; i < 2 && o == 0 && g_extra.displays; ++i) {
            c->PSSetShaderResources(0, 1, (i ? k.screen2 : k.screen).srv.GetAddressOf());
            qvfr::clones::NewPsViewEpoch();
            if (!i) Shade(k.obj.Get(), k.display.Get());
            if (i) c->OMSetBlendState(k.add.Get(), nullptr, ~0u);
            Window(false, 13, f.object[e][8][0], 464);
            c->DrawIndexed(12 * 12 * 6, 0, 0);
            c->OMSetBlendState(nullptr, nullptr, ~0u);
            Window(false, 13, f.object[e][i ? 5 : 2][0], 464);
            c->Draw(12 * 12 * 6, 0);
        }
    }
    ID3D11ShaderResourceView* none = nullptr;
    if (g_extra.display) {
        c->PSSetShaderResources(0, 1, k.screen.srv.GetAddressOf());
        qvfr::clones::NewPsViewEpoch();  // its hook, which sees the binds in the game, is not in here
        Window(false, 13, f.object[e][8][0], 464);
        Shade(k.obj.Get(), k.display.Get());
        c->DrawIndexed(12 * 12 * 6, 0, 0);
    }
    for (const UINT slot : {0u, 3u, 6u, 7u, 9u, 10u}) c->PSSetShaderResources(slot, 1, &none);
    c->OMSetRenderTargets(0, nullptr, nullptr);
}

// CForwardRender: a pass of its own target first, then transparent objects over the forward pass's color and depth; `write`:
// one of them writes depth.
Tex g_velocity[2];  // by eye
void DrawVelocity(int e, const Set& s, bool objects) {
    Frame& f = g_f;
    Shaders& k = g_s;
    ID3D11DeviceContext* c = g_ctx.Get();
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->IASetInputLayout(nullptr);
    c->RSSetState(k.rs.Get());
    c->OMSetBlendState(nullptr, nullptr, ~0u);
    c->OMSetDepthStencilState(objects ? k.test.Get() : k.off.Get(), 0);
    c->OMSetRenderTargets(1, g_velocity[e].rtv.GetAddressOf(), s.x[Depth].dsv.Get());
    Viewport(s.w, s.h);
    if (!objects) {
        Window(true, 12, f.camera[e][CamMain], 976);
        Shade(k.plain.Get(), k.camVel.Get());
        c->Draw(3, 0);
    }
    for (const int o : {0, 3, 5}) {
        if (!objects) break;
        Window(false, 13, f.object[e][o][0], 464);
        Window(true, 0, f.global[e][o], 256);
        Shade(k.obj.Get(), k.objVel.Get());
        c->Draw(12 * 12 * 6, 0);
    }
    c->OMSetRenderTargets(0, nullptr, nullptr);
}
void DrawTransparent(int e, const Set& s, bool write) {
    Frame& f = g_f;
    Shaders& k = g_s;
    ID3D11DeviceContext* c = g_ctx.Get();
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->IASetInputLayout(nullptr);
    c->RSSetState(k.rs.Get());
    c->OMSetBlendState(k.alpha.Get(), nullptr, ~0u);
    c->OMSetDepthStencilState(k.test.Get(), 0);
    c->OMSetRenderTargets(1, s.x[g_w->ms ? FwdMs : Fwd].rtv.GetAddressOf(), s.x[g_w->ms ? DepthMs : Depth].dsv.Get());
    Viewport(s.w, s.h);
    const UINT cam = f.camera[g_wrongCamera ? 0 : e][CamMain];
    Window(false, 12, cam, 976);
    Window(true, 12, cam, 976);
    for (const int o : {7, 6}) {
        if (write && o == 6) c->OMSetDepthStencilState(k.less.Get(), 0);
        Window(false, 13, f.object[e][o][0], 464);
        Shade(k.cam.Get(), k.glass.Get());
        c->Draw(12 * 12 * 6, 0);
    }
    c->OMSetBlendState(nullptr, nullptr, ~0u);
    c->OMSetRenderTargets(0, nullptr, nullptr);
}

// ---------------------------------------------------------------- tasks

using TaskFn = void(__fastcall*)(void*);
void *g_vtLtBuild[32], *g_vtLt[32], *g_vtBuild[32], *g_vtP1[32], *g_vtP3[32], *g_vtSsao[32], *g_vtP2[32], *g_vtP3Build[32], *g_vtTransparent[32];
struct Task {
    void** vt;
    int eye;  // -1: a focus group's (must not run)
};
enum { RanLtBuild, RanLt, RanBuild, RanP1, RanSsao, RanP2, RanP3Build, kRan };
int g_ran[2][kRan] = {}, g_focusRan = 0, g_forwardRan[2] = {}, g_focusForward = 0;
void __fastcall Finish(void*) {}
void __fastcall LtBuildExecute(void* t) { ++g_ran[static_cast<Task*>(t)->eye][0]; }
void __fastcall LtExecute(void* t) {
    const int e = static_cast<Task*>(t)->eye;
    ++g_ran[e][1];
    DrawLt(e, g_w->Out(), g_f.camera[e][CamLt], 1);
}
void __fastcall BuildExecute(void* t) {
    const int e = static_cast<Task*>(t)->eye;
    if (e < 0)
        ++g_focusRan;
    else
        ++g_ran[e][2];
}
void __fastcall P1Execute(void* t) {
    const int e = static_cast<Task*>(t)->eye;
    if (e < 0) {
        ++g_focusRan;
        return;
    }
    ++g_ran[e][3];
    const Set& s = g_w->Out();
    BindG(s);
    g_ctx->ClearDepthStencilView(s.x[Depth].dsv.Get(), D3D11_CLEAR_DEPTH, 1, 0);
    if (g_w->kind != Kind::Sr) Viewport(g_w->game.w, g_w->game.h);  // as the game: its full size first
    Viewport(s.w, s.h);
    DrawScene(e, s, false);
    g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
    BindG(s);
    DrawScene(e, s, true);
    g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
    DrawTail(e, s);
    BindG(s);  // the game binds its G-buffer again after the masks and draws nothing
    g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
}
void __fastcall P3Execute(void* t) {
    const int e = static_cast<Task*>(t)->eye;
    if (e < 0) {
        ++g_focusForward;
        return;
    }
    ++g_forwardRan[e];
    DrawForward(e, g_w->Out());
}
bool g_glassWrites = false;
int g_focusGlass = 0;  // focus groups that would draw their own transparent objects
void __fastcall TransparentExecute(void* t) {
    const int e = static_cast<Task*>(t)->eye;
    if (e < 0) return;
    // One bind follows the other without an unbind, as in the game's command list.
    if (g_extra.velocity) DrawVelocity(e, g_w->Out(), false);
    DrawTransparent(e, g_w->Out(), g_glassWrites);
    if (g_extra.velocity) DrawVelocity(e, g_w->Out(), true);
}
bool g_oneImage = true;  // the bonnet reflection reads one image in both eyes
void __fastcall SsaoExecute(void* t) {
    const int e = static_cast<Task*>(t)->eye;
    if (e < 0) return void(++g_focusRan);
    ++g_ran[e][RanSsao];
    DrawAo(g_w->Out());
}
void __fastcall P2Execute(void* t) {
    const int e = static_cast<Task*>(t)->eye;
    if (e < 0) return void(++g_focusRan);
    ++g_ran[e][RanP2];
    DrawLights(g_w->Out());
}
void __fastcall P3BuildExecute(void* t) {
    const int e = static_cast<Task*>(t)->eye;
    if (e < 0) return void(++g_focusForward);
    ++g_ran[e][RanP3Build];
}
void Run(void** vt, int group, int eye) {
    Task t{vt, eye};
    if (!mp::BeforeTask(reinterpret_cast<uint8_t*>(&t), group)) (*(TaskFn**)&t)[0x48 / 8](&t);
    mp::AfterTask(reinterpret_cast<uint8_t*>(&t));
}

struct Image {
    std::vector<uint8_t> px;
    UINT w = 0, h = 0, bpp = 0;
};
Image Read(ID3D11Texture2D* t, UINT slice = 0) {
    Image im;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    d.ArraySize = d.MipLevels = 1;
    d.BindFlags = d.MiscFlags = 0;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> st;
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &st))) return im;
    g_ctx->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, t, slice, nullptr);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(g_ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return im;
    im.w = d.Width, im.h = d.Height;
    im.bpp = d.Format == DXGI_FORMAT_R16G16B16A16_UNORM || d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : d.Format == DXGI_FORMAT_R16_FLOAT || d.Format == DXGI_FORMAT_R16_TYPELESS ? 2 : 4;
    im.px.resize((size_t)im.w * im.h * im.bpp);
    for (UINT y = 0; y < im.h; ++y) memcpy(&im.px[(size_t)y * im.w * im.bpp], (const uint8_t*)m.pData + (size_t)y * m.RowPitch, (size_t)im.w * im.bpp);
    g_ctx->Unmap(st.Get(), 0);
    return im;
}

// The forward image of a slice of the multisampled array.
Tex g_resolved;
void Resolve(UINT slice, const Set& to) {
    const Tex& from = g_w->game.x[FwdMs];
    if (!g_resolved.t) Make(g_resolved, g_w->game.w, g_w->game.h, kFormat[Fwd]);
    g_ctx->ResolveSubresource(g_resolved.t.Get(), 0, from.t.Get(), slice, kFormat[Fwd]);
    const D3D11_BOX box{0, 0, 0, to.w, to.h, 1};
    g_ctx->CopySubresourceRegion(to.x[Fwd].t.Get(), 0, 0, 0, 0, g_resolved.t.Get(), 0, &box);
}

struct Shot {
    Image view[4][kTex];  // outer L, outer R, focus L, focus R
    int ran[2][kRan] = {}, focusRan = 0, forward[2] = {}, focusForward = 0;
    Image display[2];  // the focus eyes' displays drawn again at the output size
    Image velocity[2];
    int focusGlass = 0;  // focus views whose transparent objects outer's group did not draw
};
bool g_noImages = false;  // only what ran; the frame still waits for the GPU, as the game's do

unsigned long long g_displayFrame = 1;
// The debug layer's messages. Read every frame: the queue drops new ones when it is full.
ComPtr<ID3D11InfoQueue> g_info;
UINT g_warnings = 0, g_linkage = 0;
void ReadMessages() {
    const UINT64 n = g_info ? g_info->GetNumStoredMessages() : 0;
    for (UINT64 i = 0; i < n; ++i) {
        SIZE_T len = 0;
        g_info->GetMessage(i, nullptr, &len);
        std::vector<uint8_t> buf(len);
        auto* m = reinterpret_cast<D3D11_MESSAGE*>(buf.data());
        if (FAILED(g_info->GetMessage(i, m, &len)) || m->Severity > D3D11_MESSAGE_SEVERITY_WARNING) continue;
        // The game's patched pixel shaders with one view: the view number reaches them from no shader.
        if (strstr(m->pDescription, "(SV_RenderTargetArrayIndex,0) as input, but it is not provided") ||
            strstr(m->pDescription, "(QVFR_VIEW,0) as input, but it is not provided")) {
            ++g_linkage;
            continue;
        }
        if (g_warnings++ < 8) printf("  D3D11: %s\n", m->pDescription);
    }
    if (n) g_info->ClearStoredMessages();
}

Shot RunFrame() {
    Shot s;
    World& w = *g_w;
    memcpy(w.have, w.want, sizeof(w.have));
    MapsOfR(w, false);
    memset(g_ran, 0, sizeof(g_ran));
    g_focusRan = g_focusForward = g_forwardRan[0] = g_forwardRan[1] = 0;
    for (int k = 0; k < kTex; ++k) {  // what an earlier frame left must not show
        const float junk[4] = {1, 0, 1, 1};
        for (const Set* t : {&w.game, &w.outer, &w.focus[0], &w.focus[1], &w.right}) {
            if (t->x[k].rtv) g_ctx->ClearRenderTargetView(t->x[k].rtv.Get(), junk);
            if (t->x[k].dsv) g_ctx->ClearDepthStencilView(t->x[k].dsv.Get(), D3D11_CLEAR_DEPTH, 0.3f, 0);
        }
    }
    mp::OnFrameStart(true);
    qvfr::sunfx::OnFrameStart(g_ctx.Get(), false);
    qvfr::sunfx::SetBonnetFromOuter(true);
    qvfr::sunfx::SetBonnetOneImage(g_oneImage);
    const auto& f = g_f;
    for (int e = 0; e < 2; ++e) {
        qvfr::clones::SetFocusEye(e);
        const auto window = [&](int i) {
            mp::SetWindow(i, true, f.window[i][0], f.window[i][1], f.window[i][2], f.window[i][3], w.game.w, w.game.h);
        };
        window(e);
        if (e) mp::OuterRBegin();
        qvfr::sunfx::BeginGroup(e, 0, 0, 1, 1);
        if (!e && mp::FourViewsWanted()) {
            window(1);
            fv::Eyes eyes;
            eyes.valid = true;
            for (int i = 0; i < 2; ++i) {
                Store(f.eye[i].view, eyes.view[i]);
                Store(f.eye[i].proj, eyes.proj[i]);
            }
            fv::SetEyes(eyes);
        }
        Run(g_vtLtBuild, e, e);
        Run(g_vtLt, e, e);
        Run(g_vtBuild, e, e);
        Run(g_vtP3Build, e, e);
        const auto early = [&](int i) {  // quad's EarlyMap
            if (!mp::EarlyMapWanted(i)) return;
            qvfr::clones::SetFocusEye(i);
            DrawLt(i, w.focus[i], f.focusCam[i], 2);
            qvfr::clones::SetFocusEye(e);
            mp::EarlyMapEnd(i, 0, true);
        };
        early(e);
        if (!e && mp::FourMapOfR()) early(1);
        Run(g_vtP1, e, e);
        Run(g_vtSsao, e, e);
        Run(g_vtP2, e, e);
        const auto lights = [&](int i) {  // quad's EarlyFocus
            if (!mp::EarlyWanted(i)) return;
            qvfr::clones::SetFocusEye(i);
            if (mp::EarlyBegin(i, true)) {
                DrawAo(w.focus[i]);
                DrawLights(w.focus[i]);
                mp::EarlyEnd(i, 0, true);
            }
            qvfr::clones::SetFocusEye(e);
        };
        lights(e);
        if (!e && mp::FourLightsWanted()) {
            lights(1);
            if (mp::RightLightsBegin()) {  // quad's EarlyRight
                DrawAo(w.Out());
                DrawLights(w.Out());
                mp::RightLightsEnd(0, true);
            }
        }
        const float turned[2] = {kJitter[0], kJitter[1]};
        const bool displays = g_extra.display || g_extra.displays;
        if (displays) qvfr::displayredraw::TestSetup(g_ctx.Get(), e, ++g_displayFrame / 2, turned);
        for (int i = 0; i < 2 && displays; ++i) qvfr::displayredraw::NoteOutput(3 + i, w.fw, w.fh, w.fw * 3 / 2, w.fh * 3 / 2);
        Run(g_vtP3, e, e);
        Run(g_vtTransparent, e, e);
        if (w.ms) Resolve(g_rightIn ? 2 : 0, w.Out());
        mp::EyeGroupEnd();
        qvfr::sunfx::EndGroup();
        for (int k = 0; k < kTex; ++k)
            if (*kTexName[k] && !g_noImages)
                s.view[e][k] = Read(w.Out().x[k].t.Get(), g_rightIn && w.kind == Kind::Arrays && w.have[k] && k <= LtDepth ? 2 : 0);
        if (g_extra.velocity) s.velocity[e] = Read(g_velocity[e].t.Get());
        if (e) mp::OuterREnd();
    }
    for (int e = 0; e < 2; ++e) {
        qvfr::clones::SetFocusEye(e);
        mp::FocusGroup(e, true);
        Run(g_vtBuild, 2 + e, -1);
        Run(g_vtP3Build, 2 + e, -1);
        Run(g_vtP1, 2 + e, -1);
        Run(g_vtSsao, 2 + e, -1);
        Run(g_vtP2, 2 + e, -1);
        Run(g_vtP3, 2 + e, -1);
        s.focusGlass += mp::TransparentFromOuterWhy(e) != nullptr;
        if (w.ms) Resolve(e ? 3 : 1, w.focus[e]);
        for (int k = 0; k < kTex; ++k)
            if (*kTexName[k] && k != LtMap && !g_noImages) s.view[2 + e][k] = Read(w.focus[e].x[k].t.Get(), w.mapSlices && k <= Lin ? 1 + e : 0);
    }
    for (int e = 0; e < 2 && (g_extra.display || g_extra.displays); ++e) {
        ID3D11ShaderResourceView* v[2] = {};
        if (!qvfr::displayredraw::Result(3 + e, w.fw * 3 / 2, w.fh * 3 / 2, v)) continue;
        ComPtr<ID3D11Resource> r;
        ComPtr<ID3D11Texture2D> t;
        v[0]->GetResource(&r);
        r.As(&t);
        s.display[e] = Read(t.Get(), 1);
    }
    qvfr::clones::SetFocusEye(0);
    if (g_noImages) Read(w.Out().x[Rays].t.Get());
    memcpy(s.ran, g_ran, sizeof(g_ran));
    s.focusRan = g_focusRan;
    memcpy(s.forward, g_forwardRan, sizeof(g_forwardRan));
    s.focusForward = g_focusForward;
    mp::TestEnd();
    ReadMessages();
    return s;
}

// ---------------------------------------------------------------- checks

float HalfToFloat(uint16_t h) {
    const int e = (h >> 10) & 31;
    const float m = (h & 1023) / 1024.0f, v = e ? std::ldexp(1 + m, e - 15) : std::ldexp(m, -14);
    return h & 0x8000 ? -v : v;
}
// The share of pixels that differ by more than a little.
double Differ(const Image& a, const Image& b, int tex) {
    if (a.px.size() != b.px.size() || a.px.empty()) return 1;
    size_t bad = 0;
    const size_t n = (size_t)a.w * a.h;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t *p = &a.px[i * a.bpp], *q = &b.px[i * b.bpp];
        bool d = false;
        if (tex == Lin || tex == Depth) {
            float x, y;
            memcpy(&x, p, 4), memcpy(&y, q, 4);
            d = std::fabs(x - y) > (tex == Depth ? 2e-4f : 5e-4f);
        } else if (tex == Mask || tex == Rays || tex == Ao) {
            uint16_t x, y;
            memcpy(&x, p, 2), memcpy(&y, q, 2);
            d = std::fabs(HalfToFloat(x) - HalfToFloat(y)) > 0.01f;
        } else if (tex == Fwd) {
            for (int k = 0; k < 4; ++k) {
                uint16_t x, y;
                memcpy(&x, p + 2 * k, 2), memcpy(&y, q + 2 * k, 2);
                d = d || !(std::fabs(HalfToFloat(x) - HalfToFloat(y)) <= 0.016f);
            }
        } else if (a.bpp == 8) {
            for (int k = 0; k < 4; ++k) {
                uint16_t x, y;
                memcpy(&x, p + 2 * k, 2), memcpy(&y, q + 2 * k, 2);
                d = d || std::abs(x - y) > 1300;
            }
        } else {
            for (int k = 0; k < 4; ++k) d = d || std::abs(p[k] - q[k]) > 4;
        }
        bad += d;
    }
    return (double)bad / (double)n;
}
const char* const kView[4] = {"outer L", "outer R", "focus L", "focus R"};
bool g_noDepths = false;    // the depths are not compared: as drawn on one side, a little behind on the other
bool g_ownForward = false;  // outer L's forward pass draws the right eye's too: one set of matrices, all images compare
bool g_gameDepth = false;  // the depth of view 1 and outer R as in the game (mvr_depth_*)
bool AmdCard() { return g_smokeInstancing && g_smokeVendor == 0x1002; }
bool Same(const Shot& want, const Shot& got, double limit, bool print, bool all = false) {
    bool ok = true;
    for (int v = 0; v < 4; ++v)
        for (int k = 0; k < kTex; ++k) {
            const Image &a = want.view[v][k], &b = got.view[v][k];
            if (a.px.empty() && b.px.empty()) continue;
            // The forward pass of the right eye draws with the engine's matrices over the depth of the derived ones: it needs
            // the depth the game gets, a little behind (g_gameDepth), and only without that outer R's depth can be compared.
            if (!all && ((g_gameDepth && v == 1) || (g_noDepths && (v || g_w->kind == Kind::Sr))) && k == Depth) continue;
            if (!all && !g_gameDepth && !g_ownForward && (v == 1 || v == 3) && k == Fwd) continue;
            const bool bits = a.px == b.px;
            const double d = Differ(a, b, k);
            // With NVIDIA's Multi-View Rendering the old way moves outer into the corner by a matrix, which rounds.
            const bool exact = all || (v == 0 && (g_smokeInstancing || g_w->kind != Kind::Sr));
            // Another shader compiler than NVIDIA's rounds the interpolated value of its own patched shader.
            const bool rounds = AmdCard() && !all && (k == Lin || k == Ao) && d < 1e-4;
            const bool good = exact ? bits || rounds : d <= limit;
            if (!good || print)
                printf("    %-8s %-14s %s%.3f%% of the pixels%s\n", kView[v], kTexName[k], bits ? "the same bits, " : "", 100 * d, good ? "" : "  <-- FAIL");
            ok = ok && good;
        }
    return ok;
}
// Outer L's passes drew all of outer R's.
bool AllFromL(const Shot& s) {
    for (int i = 0; i < kRan; ++i)
        if (s.ran[1][i] || s.ran[0][i] != 1) return false;
    return s.focusRan == 0 && s.forward[0] == 1 && s.forward[1] == 0 && s.focusForward == 0 && s.focusGlass == 0;
}
// Which of outer R's tasks up to the G-buffer ran: 0 none, 1 all; lit: its SSAO and lights ran in its own group.
bool Drawn(const Shot& s, int k, int lit = 1) {
    for (int i = 0; i <= RanP1; ++i)
        if (s.ran[1][i] != k || s.ran[0][i] != 1) return false;
    return s.ran[0][RanSsao] == 1 && s.ran[0][RanP2] == 1 && s.ran[1][RanSsao] == lit && s.ran[1][RanP2] == lit && s.ran[1][RanP3Build] == 1 && s.focusRan == 0 && s.forward[0] == 1 && s.forward[1] == 1 && s.focusForward == 0;
}

// `x`: a color of its own as slice `slice` of `arr`.
bool SliceOf(Tex& x, const Tex& arr, DXGI_FORMAT f, UINT slice) {
    const CD3D11_RENDER_TARGET_VIEW_DESC r(D3D11_RTV_DIMENSION_TEXTURE2DARRAY, f, 0, slice, 1);
    const CD3D11_SHADER_RESOURCE_VIEW_DESC v(D3D11_SRV_DIMENSION_TEXTURE2DARRAY, f, 0, 1, slice, 1);
    x = Tex{};
    x.t = arr.t;
    return SUCCEEDED(g_dev->CreateRenderTargetView(x.t.Get(), &r, &x.rtv)) && SUCCEEDED(g_dev->CreateShaderResourceView(x.t.Get(), &v, &x.srv));
}
bool MakeWorld(World& w, Kind kind, UINT gw, UINT gh, UINT fw, UINT fh, UINT ow, UINT oh, bool ms = false, bool mapSlices = false) {
    w = World{};
    w.kind = kind;
    w.mapSlices = mapSlices;
    w.ms = ms;
    w.ow = ow, w.oh = oh, w.fw = fw, w.fh = fh;
    bool ok = w.game.Make(gw, gh, gw, gh, kind == Kind::Arrays ? 4 : 1);
    for (Set& f : w.focus) ok = ok && f.Make(fw, fh, gw, gh);
    if (kind == Kind::Sr) ok = ok && w.outer.Make(ow, oh, ow, oh);
    for (int k = LtA; k <= LtMap && kind == Kind::Sr && ok; ++k) {
        w.ownR[k] = w.focus[1].x[k];
        if (!mapSlices) continue;
        ok = Make(w.game.x[k], gw, gh, kFormat[k], 4) && SliceOf(w.focus[0].x[k], w.game.x[k], kFormat[k], 1) &&
             SliceOf(w.ownR[k], w.game.x[k], kFormat[k], 3);
    }
    for (int k = Color; k <= Lin && mapSlices && ok; ++k) {
        Tex arr;
        ok = Make(arr, fw, fh, kFormat[k], 3) && SliceOf(w.focus[0].x[k], arr, kFormat[k], 1) && SliceOf(w.focus[1].x[k], arr, kFormat[k], 2);
    }
    MapsOfR(w, true);
    const Set& s = w.Shared();
    ok = ok && w.right.Make(s.w, s.h, s.lw, s.lh);
    for (int k = FwdMs; k < kTex && ms && ok; ++k) {
        ok = MakeMs(w.game.x[k], gw, gh, kFormat[k]);
        w.right.x[k].t = w.game.x[k].t;
        ok = ok && MsViews(w.right.x[k], kFormat[k], 2);
    }
    for (int k = 0; k <= LtDepth && kind == Kind::Arrays && ok; ++k) {
        Tex& x = w.right.x[k];
        x.t = s.x[k].t;
        if (x.dsv) {
            const CD3D11_DEPTH_STENCIL_VIEW_DESC v(D3D11_DSV_DIMENSION_TEXTURE2DARRAY, k == LtDepth ? DXGI_FORMAT_D16_UNORM : DXGI_FORMAT_D32_FLOAT, 0, 2, 1);
            ok = SUCCEEDED(g_dev->CreateDepthStencilView(x.t.Get(), &v, x.dsv.ReleaseAndGetAddressOf()));
        } else {
            const CD3D11_RENDER_TARGET_VIEW_DESC r(D3D11_RTV_DIMENSION_TEXTURE2DARRAY, kFormat[k], 0, 2, 1);
            const CD3D11_SHADER_RESOURCE_VIEW_DESC v(D3D11_SRV_DIMENSION_TEXTURE2DARRAY, kFormat[k], 0, 1, 2, 1);
            ok = SUCCEEDED(g_dev->CreateRenderTargetView(x.t.Get(), &r, x.rtv.ReleaseAndGetAddressOf())) &&
                 SUCCEEDED(g_dev->CreateShaderResourceView(x.t.Get(), &v, x.srv.ReleaseAndGetAddressOf()));
        }
    }
    return ok;
}
void Use(World& w) {
    g_w = &w;
    const bool sr = w.kind == Kind::Sr;
    mp::SetSizes(w.game.w, w.game.h, w.game.w, w.game.h, w.fw, w.fh);
    mp::SetSceneSizes(sr ? w.ow : 0, sr ? w.oh : 0, sr ? w.fw : 0, sr ? w.fh : 0);
    mp::SetSrActive(sr);
    mp::TestOriginal(&Original);
    mp::TestNative(&IsArray, &WantArray, &Slice);
    mp::TestViewClones(&ViewSlice, &ViewTwin);
    MapsOfR(w, true);
}

// Frames until outer R's passes come from outer L's (at most `max`); 0: they never did.
int WarmUp(int max = 40, int lit = 1) {
    for (int i = 1; i <= max; ++i)
        if (Drawn(RunFrame(), 0, lit)) return i;
    return 0;
}

int WarmUpForward(int max = 60) {
    for (int i = 1; i <= max; ++i)
        if (AllFromL(RunFrame())) return i;
    return 0;
}

ComPtr<ID3DBlob> Compile(const char* entry, const char* target) {
    ComPtr<ID3DBlob> code, err;
    if (FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, "four_views_smoke", nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                          &code, &err)))
        printf("D3DCompile %s: %s\n", entry, err ? (const char*)err->GetBufferPointer() : "?");
    return code;
}
bool MakeShaders() {
    Shaders& s = g_s;
    bool ok = true;
    ComPtr<ID3DBlob> instCode;
    const auto vs = [&](const char* n, ComPtr<ID3D11VertexShader>& o) {
        const auto b = Compile(n, "vs_5_0");
        ok = ok && b && SUCCEEDED(g_dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &o));
        if (!strcmp(n, "VSInst")) instCode = b;
    };
    const auto ps = [&](const char* n, ComPtr<ID3D11PixelShader>& o) {
        const auto b = Compile(n, "ps_5_0");
        ok = ok && b && SUCCEEDED(g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &o));
    };
    vs("VSObj", s.obj), vs("VSCam", s.cam), vs("VSInst", s.inst), vs("VSPrev", s.prev), vs("VSFull", s.full), vs("VSPlain", s.plain), vs("VSWide", s.wide);
    ps("PSObj", s.gObj), ps("PSCam", s.gCam), ps("PSTrack", s.gTrack), ps("PSSky", s.gSky), ps("PSNew", s.gNew), ps("PSLt", s.lt);
    ps("PSLtLast", s.ltLast), ps("PSSun", s.sun), ps("PSMaskObj", s.maskObj), ps("PSRays", s.rays), ps("PSFwd", s.fwd), ps("PSFwd", s.fwdSun), ps("PSCamVel", s.camVel), ps("PSObjVel", s.objVel), ps("PSGself", s.gSelf);
    ps("PSAo", s.ao), ps("PSOver", s.over), ps("PSLights", s.lights), ps("PSPaint", s.paint), ps("PSGlass", s.glass), ps("PSDisplay", s.display);
    {
        ok = ok && Make(s.screen, 300, 170, DXGI_FORMAT_R8G8B8A8_UNORM);
        std::vector<uint32_t> px(300 * 170);
        for (UINT i = 0; i < px.size(); ++i) px[i] = 0xFF000000u | ((i % 300 / 20 + i / 300 / 15) % 3 ? 0x30u : 0xE0A020u) | (i % 300) / 3;
        if (ok) g_ctx->UpdateSubresource(s.screen.t.Get(), 0, nullptr, px.data(), 300 * 4, 0);
        ok = ok && Make(s.screen2, 300, 170, DXGI_FORMAT_R8G8B8A8_UNORM);
        for (UINT i = 0; i < px.size(); ++i) px[i] = 0xFF000000u | (i % 300 / 30 % 2 ? 0x800020u : 0x107010u);
        if (ok) g_ctx->UpdateSubresource(s.screen2.t.Get(), 0, nullptr, px.data(), 300 * 4, 0);
    }
    vs("VSOver", s.overVs);
    {  // the overlay counts as the game's known one, which reads its texture in slot 0
        const char* src = "cbuffer C : register(b12) { float4 screenSpaceDimensions : packoffset(c24); float4 viewportPixelDimensions : packoffset(c29); };"
                          "Texture2D inputSrcTextureMap_tex : register(t0); SamplerState smp : register(s0);"
                          "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target {"
                          " return inputSrcTextureMap_tex.Sample(smp, min(uv, screenSpaceDimensions.xy - 1.0 / viewportPixelDimensions.xy)); }";
        ComPtr<ID3DBlob> b;
        ok = ok && SUCCEEDED(D3DCompile(src, strlen(src), "overlay", nullptr, nullptr, "main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b, nullptr));
        if (b) qvfr::mvrps::TestComposite(b->GetBufferPointer(), b->GetBufferSize());
        ok = ok && b && SUCCEEDED(g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &s.clouds));
    }
    if (!ok) return false;
    const D3D11_INPUT_ELEMENT_DESC el{"PLACE", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1};
    const float places[3][4] = {{-0.6f, 0.4f, 0, 0.2f}, {0.5f, 0.5f, 0.1f, 0.6f}, {0.2f, -0.6f, 0, 0.9f}};
    uint16_t index[12 * 12 * 6];
    for (UINT i = 0; i < std::size(index); ++i) index[i] = (uint16_t)i;
    const CD3D11_BUFFER_DESC vb(sizeof(places), D3D11_BIND_VERTEX_BUFFER), ib(sizeof(index), D3D11_BIND_INDEX_BUFFER);
    const D3D11_SUBRESOURCE_DATA vd{places, 0, 0}, id{index, 0, 0};
    CD3D11_DEPTH_STENCIL_DESC dd{CD3D11_DEFAULT()};
    dd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    ok = SUCCEEDED(g_dev->CreateInputLayout(&el, 1, instCode->GetBufferPointer(), instCode->GetBufferSize(), &s.layout)) &&
         SUCCEEDED(g_dev->CreateBuffer(&vb, &vd, &s.places)) && SUCCEEDED(g_dev->CreateBuffer(&ib, &id, &s.index)) &&
         SUCCEEDED(g_dev->CreateDepthStencilState(&dd, &s.less));
    dd.DepthEnable = FALSE;
    CD3D11_RASTERIZER_DESC rd{CD3D11_DEFAULT()};
    rd.CullMode = D3D11_CULL_NONE;
    CD3D11_BLEND_DESC bd{CD3D11_DEFAULT()};
    bd.RenderTarget[0] = {TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 15};
    CD3D11_BLEND_DESC md{CD3D11_DEFAULT()};
    md.RenderTarget[0] = {TRUE, D3D11_BLEND_ZERO, D3D11_BLEND_SRC_COLOR, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 15};
    ok = ok && SUCCEEDED(g_dev->CreateBlendState(&md, &s.mul));
    md.RenderTarget[0] = {TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 15};
    CD3D11_DEPTH_STENCIL_DESC td{CD3D11_DEFAULT()};
    td.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    td.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    ok = ok && SUCCEEDED(g_dev->CreateBlendState(&md, &s.alpha)) && SUCCEEDED(g_dev->CreateDepthStencilState(&td, &s.test));
    CD3D11_SAMPLER_DESC sd{CD3D11_DEFAULT()};
    ok = ok && SUCCEEDED(g_dev->CreateDepthStencilState(&dd, &s.off)) && SUCCEEDED(g_dev->CreateRasterizerState(&rd, &s.rs)) &&
         SUCCEEDED(g_dev->CreateBlendState(&bd, &s.add)) && SUCCEEDED(g_dev->CreateSamplerState(&sd, &s.smp));
    g_ctx->IASetIndexBuffer(s.index.Get(), DXGI_FORMAT_R16_UINT, 0);
    return ok;
}

// ---------------------------------------------------------------- the module's hooks as quad's and the clones' call them

using OmFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using ClearRtvFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT[4]);
using ClearDsvFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
using VpFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
OmFn o_om = nullptr;
ClearRtvFn o_clearRtv = nullptr;
ClearDsvFn o_clearDsv = nullptr;
VpFn o_vp = nullptr;
void STDMETHODCALLTYPE D_Om(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    ID3D11RenderTargetView* mr[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* md = nullptr;
    if (mp::MapTargets(c, n, rtv, dsv, mr, &md)) {
        rtv = mr;
        dsv = md;
    }
    o_om(c, n, rtv, dsv);
}
void STDMETHODCALLTYPE D_ClearRtv(ID3D11DeviceContext* c, ID3D11RenderTargetView* v, const FLOAT col[4]) { o_clearRtv(c, mp::MapClear(c, v, col), col); }
void STDMETHODCALLTYPE D_ClearDsv(ID3D11DeviceContext* c, ID3D11DepthStencilView* v, UINT f, FLOAT d, UINT8 s) { o_clearDsv(c, mp::MapClear(c, v, f, d, s), f, d, s); }
void STDMETHODCALLTYPE D_Vp(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* vps) {
    D3D11_VIEWPORT m[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    if (vps && n) {
        memcpy(m, vps, n * sizeof(*m));
        if (mp::MapViewports(c, n, m)) vps = m;
    }
    o_vp(c, n, vps);
}

// The engine's velocity pass of outer R, on the depth outer L's passes drew with matrices of their own rounding.
template <class Check>
void RunVelocity(Check&& check, std::vector<std::unique_ptr<World>>& worlds) {
    World &plain = *worlds[0], &arrays = *worlds[1], &sr = *worlds[4];
    printf("Outer R's velocity pass after its transparent objects, a cockpit's distances\n");
    for (World* w : {&plain, &arrays, &sr}) {
        Use(*w);
        g_nearScene = 0.15;
        for (const double error : {0.0001, 0.00025}) {
            g_eyeError = error;
            MakeFrame(*w, 0);
            for (Tex& t : g_velocity)
                if (!check(Make(t, w->ow, w->oh, DXGI_FORMAT_R16G16_FLOAT), "a velocity target")) return;
            g_extra.velocity = true;
            mp::TestDepthBias(-1, 0, false);  // as in the game
            mp::SetFourViews(false);
            RunFrame();
            const Shot old = RunFrame();
            const auto apart = [&](const Shot& got, int e, int& camera) {  // pixels with another vector, those with the camera's
                const Image &a = old.velocity[e], &b = got.velocity[e];
                int n = 0;
                camera = 0;
                for (size_t i = 0; i + 3 < a.px.size() && i < b.px.size(); i += 4) {
                    uint16_t x, y;
                    memcpy(&x, &a.px[i], 2), memcpy(&y, &b.px[i], 2);
                    if (HalfToFloat(x) >= 500) continue;  // the sky and what has no velocity draw
                    n += std::fabs(HalfToFloat(x) - HalfToFloat(y)) > 0.01f;
                    camera += HalfToFloat(y) >= 500;
                }
                return n;
            };
            {  // without the four views: as without focus's transparent objects in outer's CForwardRender
                mp::SetForwardTransparent(0);
                RunFrame();
                const Shot plainTask = RunFrame();
                mp::SetForwardTransparent(2);
                int camera[2], n[2];
                for (int e = 0; e < 2; ++e) n[e] = apart(plainTask, e, camera[e]);
                printf("    the transparent objects of focus in its own task: outer L %d px, outer R %d px differ\n", n[0], n[1]);
                check(!n[0] && !n[1], "the velocity pass is the same without the four views");
            }
            for (const int mode : {1, 3}) {
                mp::SetFourViews(mode);
                if (!check(mode == 3 ? WarmUpForward() > 0 : WarmUp() > 0, mode == 3 ? "the forward pass with four views" : "the G-buffer with four views")) continue;
                const Shot four = RunFrame();
                int camera[2], n[2];
                for (int e = 0; e < 2; ++e) n[e] = apart(four, e, camera[e]);
                const int all = (int)(w->ow * w->oh);
                printf("    mode %d, matrices %.2f mm apart: outer L %d px (%d the camera's), outer R %d px (%d the camera's) of %d; outer R's forward %.3f%%\n", mode,
                       1000 * error, n[0], camera[0], n[1], camera[1], all, 100 * Differ(old.view[1][Fwd], four.view[1][Fwd], Fwd));
                // In the corner layout by NVIDIA's MVR the old way tests outer against a depth made wider at the edges.
                check((w == &sr && !g_smokeInstancing ? n[0] * 150 < all : !n[0]) && n[1] * 400 < all && camera[1] * 400 < all, "every object keeps its own motion");
            }
            mp::SetFourViews(false);
            mp::TestDepthBias(0, 0, false);
            g_extra.velocity = false;
        }
        g_nearScene = 1, g_eyeError = 0;
    }
}

// The displays that are drawn a second time (display_redraw.h) while the forward pass draws four views, and the draws after them.
template <class Check>
void RunDisplays(Check&& check, std::vector<std::unique_ptr<World>>& worlds, double kLimit) {
    World &plain = *worlds[0], &arrays = *worlds[1], &sr = *worlds[4];
    for (int kind = 0; kind < 2; ++kind)
    for (World* w : {&plain, &arrays, &sr}) {
        const char* on = w == &plain ? "single textures" : w == &arrays ? "arrays" : "DLSS SR";
        printf("%s (%s)\n", kind ? "Two cockpit displays in the middle of the forward pass" : "A cockpit display drawn again for both focus views", on);
        Use(*w);
        MakeFrame(*w, 0);
        (kind ? g_extra.displays : g_extra.display) = true;
        mp::SetStateTrack(kind ? 2 : 1);  // 2: the state read back at every draw
        mp::SetFourViews(false);
        for (int i = 0; i < 20; ++i) RunFrame();  // its mesh is found within some frames
        const Shot old = RunFrame();
        mp::SetFourViews(3);
        g_ownForward = true;
        check(!old.display[0].px.empty() && !old.display[1].px.empty() && Differ(old.display[0], old.display[1], Fwd) > 0.02, "the old way draws each eye's");
        if (check(WarmUpForward() > 0, "the forward pass with four views")) {
            const Shot four = RunFrame();
            check(AllFromL(four) && Same(old, four, kLimit, false), "all four views");
            for (int e = 0; e < 2; ++e) {
                const double d = Differ(old.display[e], four.display[e], Fwd);
                printf("    focus %s's display %.3f%% of the pixels\n", e ? "R" : "L", 100 * d);
                check(d <= 0.002, "its display as the old way draws it");
            }
        }
        g_ownForward = false;
        mp::SetFourViews(false);
        g_extra = Extra{};
        mp::SetStateTrack(1);
        qvfr::displayredraw::TestSetup(nullptr, -1, 0, nullptr);
    }
    qvfr::displayredraw::Shutdown();
}

// The way by Multi-View Rendering gives way to four instances, without a stop and without a view missing something.
template <class Check>
void RunPairs(Check&& check, std::vector<std::unique_ptr<World>>& worlds, double kLimit) {
    for (World* at : {worlds[1].get(), worlds[4].get()}) {
    World& w = *at;
    printf("%s\n", w.kind == Kind::Sr ? "DLSS SR" : "Arrays");
    Use(w);
    MakeFrame(w, 0);
    g_ownForward = true;
    mp::SetFourPairs(false);
    mp::SetFourViews(3);
    check(WarmUpForward() > 0, "the forward pass with four views");
    const Shot four = RunFrame();
    g_extra.wideVs = true;
    const Shot fourWide = RunFrame();
    g_extra.wideVs = false;
    check(AllFromL(four) && AllFromL(fourWide), "every view by four instances");
    if (g_smokeInstancing || g_smokeFourInstances) {
        printf("  no Multi-View Rendering here: the rest SKIPPED\n");
        g_ownForward = false;
        mp::SetFourViews(false);
        continue;
    }
    mp::SetFourPairs(true);
    RunFrame();
    const auto draws = [&](Shot* s) {  // of a frame: by MVR, by four instances in a pass by MVR
        const mp::TestFourState a = mp::TestFourGet();
        const Shot got = RunFrame();
        const mp::TestFourState b = mp::TestFourGet();
        if (s) *s = got;
        return std::make_pair(b.pairDraws - a.pairDraws, b.pairNot - a.pairNot);
    };
    const mp::TestFourState before = mp::TestFourGet();
    printf("A vertex shader without one for Multi-View Rendering\n");
    {
        Shot s;
        const auto by = draws(&s);
        check(by.first > 5 && AllFromL(s) && Same(four, s, kLimit, false), "every view by MVR");
        g_extra.wideVs = true;
        const auto hit = draws(&s);
        printf("  draws by MVR %llu, by four instances %llu\n", hit.first, hit.second);
        check(hit.second == by.second + 1 && AllFromL(s), "its draw goes by four instances in the same pass");
        const auto next = draws(&s);
        check(!next.first && !next.second && AllFromL(s) && Same(fourWide, s, 0, false, true), "the next frame does as a whole, bit for bit");
        printf("  reason: %s\n", mp::TestFourGet().pairWhy.c_str());
        g_extra.wideVs = false;
        g_noImages = true;
        int n = 0;
        while (n < 700 && !draws(nullptr).first) ++n;
        g_noImages = false;
        printf("  by MVR again after %d frames\n", n);
        check(n > 500 && n < 700, "and by MVR again after a pause");
        check(Same(four, RunFrame(), kLimit, false), "every view");
    }
    printf("A driver that refuses to switch the views\n");
    {
        Shot s;
        mp::TestPairFault(true);
        const auto hit = draws(&s);
        check(hit.first <= 1 && !hit.second, "the frame goes on by four instances");
        check(AllFromL(s) && Same(four, s, kLimit, false), "no view misses anything");
        const auto next = draws(&s);
        check(!next.first && !next.second && AllFromL(s) && Same(four, s, 0, false, true), "from then on, bit for bit");
        printf("  reason: %s\n", mp::TestFourGet().pairWhy.c_str());
        mp::TestPairFault(false);
        check(!draws(nullptr).first, "until the setting goes on again");
        mp::SetFourPairs(false);
        mp::SetFourPairs(true);
        RunFrame();
        check(draws(&s).first > 5 && Same(four, s, kLimit, false), "then by MVR");
    }
    const mp::TestFourState after = mp::TestFourGet();
    check(after.stops == before.stops && after.fwdStops == before.fwdStops && mp::On(), "none of it stopped a pass");
    g_ownForward = false;
    mp::SetFourViews(false);
    }
}

// What ends the forward pass with four views, and what goes on in it.
template <class Check>
void RunForwardStops(Check&& check, std::vector<std::unique_ptr<World>>& worlds, double kLimit) {
    World& plain = *worlds[0];
    World& arrays = *worlds[1];
    World& multi = *worlds[3];
    World& sr = *worlds[4];
    printf("A wrong camera of the right eye with the forward pass\n");
    {
        Use(arrays);
        MakeFrame(arrays, 0);
        mp::SetFourViews(3);
        check(WarmUpForward() > 0, "the forward pass with four views");
        const auto good = fv::CheckGet().good, bad = fv::CheckGet().bad;
        for (int i = 0; i < 320; ++i) RunFrame();
        check(fv::CheckGet().good > good && fv::CheckGet().bad == bad, "the checks take outer R's camera from its CForwardRender");
        g_wrongCamera = true;
        int n = 0;
        for (; n < 400 && AllFromL(RunFrame()); ++n) {
        }
        printf("  stopped after %d frames: %s\n", n, mp::TestFourGet().why.c_str());
        check(n < 400 && fv::CheckGet().bad > bad, "a wrong one stops them");
        g_wrongCamera = false;
        check(WarmUpForward(400) > 0, "and a good one lets them start again");
        mp::SetFourViews(false);
    }

    // What ends them in the forward pass costs that pass alone: outer R gets its images back and draws its own.
    const auto endsForward = [&](const char* name, World& w, const std::function<void(bool)>& change, bool counted) {
        printf("%s\n", name);
        Use(w);
        MakeFrame(w, 0);
        mp::TestDepthBias(-1, 0, false);  // outer R's own forward pass needs the depth as the game gets it
        g_gameDepth = g_noDepths = true;
        mp::SetFourViews(false);
        change(true);
        RunFrame();
        const Shot old = RunFrame();
        change(false);
        mp::SetFourViews(3);
        const mp::TestFourState was = mp::TestFourGet();
        if (check(WarmUpForward() > 0, "the forward pass with four views")) {
            change(true);
            const Shot hit = RunFrame();
            const mp::TestFourState st = mp::TestFourGet();
            check(hit.ran[1][RanP1] == 0 && hit.ran[1][RanSsao] == 0 && hit.ran[1][RanP2] == 0 && hit.ran[1][RanP3Build] == 1 && hit.forward[1] == 1,
                  "outer R records and draws its forward pass in the same frame, and only that");
            check(st.litGiven == was.litGiven + 1 && hit.focusRan == 0 && hit.focusForward == 0 && mp::On(), "on the images outer L's group made, MVR stays on");
            check(Same(old, hit, kLimit, false), "no view misses anything");
            printf("  reason: %s\n", st.fwdWhy.c_str());
            check(!st.fwdWhy.empty(), "with a reason");
            const Shot next = RunFrame();
            check(next.forward[1] == 1 && Same(old, next, kLimit, false), "the next frame too");
            change(false);
            if (counted) check(Drawn(RunFrame(), 0) && WarmUpForward(400) > 0, "the G-buffer goes on, and later the forward pass");
        }
        mp::SetFourViews(false);
        mp::TestDepthBias(0, 0, false);
        g_gameDepth = g_noDepths = false;
    };
    for (World* w : {&plain, &arrays, &multi, &sr}) {
        const std::string on = w == &plain ? " (single textures)" : w == &arrays ? " (arrays)" : w == &multi ? " (multisampled)" : " (DLSS SR)";
        endsForward(("A refused shader in the forward pass" + on).c_str(), *w, [](bool x) { g_extra.refusedFwd = x; }, true);
        endsForward(("A refused shader in the forward pass's target of half the size" + on).c_str(), *w, [](bool x) { g_extra.refusedHalf = x; }, true);
    }
    qvfr::sunfx::TestRegister(g_s.fwdSun.Get(), qvfr::sunfx::KindRays);
    endsForward("The sun's rays inside the forward pass", arrays, [](bool x) { g_extra.effect = x; }, true);
    printf("Lights that write the depth\n");
    {
        Use(arrays);
        MakeFrame(arrays, 0);
        mp::TestDepthBias(-1, 0, false);
        g_gameDepth = g_noDepths = true;
        mp::SetFourViews(false);
        g_extra.litDepth = true;
        RunFrame();
        const Shot old = RunFrame();
        g_extra.litDepth = false;
        mp::SetFourViews(3);
        if (check(WarmUpForward() > 0, "the forward pass with four views")) {
            const mp::TestFourState was = mp::TestFourGet();
            g_extra.litDepth = true;
            const Shot hit = RunFrame();
            const mp::TestFourState now = mp::TestFourGet();
            printf("  reason: %s\n", now.fwdWhy.c_str());
            check(Drawn(hit, 0) && now.litWrites == was.litWrites + 1 && now.fwd == was.fwd, "outer R runs its own lights and forward pass in the same frame");
            check(Same(old, hit, kLimit, false), "no view misses anything");
            check(!WarmUpForward(60), "and as long as they do");
            g_extra.litDepth = false;
            check(WarmUpForward(400) > 0, "then from outer L again");
        }
        mp::SetFourViews(4);
        g_extra.litDepth = g_extra.effect = true;
        RunFrame();
        const mp::TestFourState was = mp::TestFourGet();
        RunFrame();
        const mp::TestFourState now = mp::TestFourGet();
        check(now.litWrites == was.litWrites + 1 && now.effectsIn == was.effectsIn + 2 && now.fwdWould == was.fwdWould && now.would == was.would + 1,
              "only watched: both are counted, the forward pass could not, the G-buffer could");
        g_extra = Extra{};
        mp::SetFourViews(false);
        mp::TestDepthBias(0, 0, false);
        g_gameDepth = g_noDepths = false;
    }
    for (const int draw : {17, 18, 19, 20}) {
        endsForward(("An exception at draw " + std::to_string(draw)).c_str(), arrays, [&](bool x) {
            if (mp::GetFourViews()) mp::TestFourFault(x ? draw : 0);
        }, false);
    }
    printf("An exception at the end of the forward pass\n");
    for (World* w : {&plain, &arrays, &sr}) {
        Use(*w);
        MakeFrame(*w, 0);
        mp::TestDepthBias(-1, 0, false);
        g_gameDepth = g_noDepths = true;
        mp::SetFourViews(false);
        RunFrame();
        const Shot old = RunFrame();
        mp::SetFourViews(3);
        if (check(WarmUpForward() > 0, "the forward pass with four views")) {
            mp::TestLiveFault(1, true);
            Shot hit = RunFrame();
            mp::TestLiveFault(0, true);
            // Focus L draws its whole image in its own group, as after a fault of the old way's pass; these fake groups draw nothing.
            check(hit.focusForward > 0 && hit.forward[1] == 1 && hit.ran[1][RanP3Build] == 1 && mp::On(), "outer R and focus L draw their own, MVR stays on");
            for (int k = 0; k < kTex; ++k) hit.view[2][k] = old.view[2][k];
            check(Same(old, hit, kLimit, false), "the other views miss nothing");
            printf("  reason: %s\n", mp::TestFourGet().fwdWhy.c_str());
            const Shot next = RunFrame();
            check(Drawn(next, 1) && Same(old, next, kLimit, false), "the next frame the old way");
        }
        mp::SetFourViews(false);
        mp::TestDepthBias(0, 0, false);
        g_gameDepth = g_noDepths = false;
    }

    printf("Transparent objects that write depth\n");
    for (World* w : {&plain, &arrays, &multi, &sr}) {
        Use(*w);
        MakeFrame(*w, 0);
        g_glassWrites = g_ownForward = true;
        mp::SetFourViews(false);
        RunFrame();
        const Shot old = RunFrame();
        mp::SetFourViews(3);
        check(WarmUpForward() > 0, "the forward pass with four views");
        const Shot four = RunFrame();
        check(AllFromL(four) && Same(old, four, kLimit, false), "all four views");
        g_ownForward = false;
        mp::SetFourViews(false);
        check(Same(old, RunFrame(), 0, false, true), "off again: the old way bit for bit");
        g_glassWrites = false;
    }
}

template <class Check>
void RunStops(Check&& check, std::vector<std::unique_ptr<World>>& worlds, double kLimit) {
    // What ends the four views: the frame must be the old way's bit for bit but for outer L's and focus L's draws before it.
    const auto ends = [&](const char* name, World& w, const std::function<void(bool)>& change, bool returns) {
        printf("%s\n", name);
        Use(w);
        MakeFrame(w, 0);
        mp::SetFourViews(false);
        change(true);
        RunFrame();
        const Shot old = RunFrame();
        change(false);
        mp::SetFourViews(true);
        if (!check(WarmUp() > 0, "the four views start")) return;
        change(true);
        const Shot hit = RunFrame();
        const mp::TestFourState st = mp::TestFourGet();
        check(Drawn(hit, 1) || (hit.ran[1][2] == 1 && hit.ran[1][3] == 1), "outer R records and draws its own G-buffer in the same frame");
        check(hit.focusRan == 0 && mp::On(), "focus still gets outer's, MVR stays on");
        check(Same(old, hit, kLimit, false), "no view misses anything");
        const auto block = std::max_element(st.blocks.begin(), st.blocks.end(), [](const auto& a, const auto& b) { return a.stops < b.stops; });
        printf("  reason: %s\n", st.why.c_str());
        bool named = false;
        for (const auto& b : st.blocks) named = named || (b.stops && b.text.find(st.why) != std::string::npos);
        check(!st.why.empty() && block != st.blocks.end() && named, "with a reason, counted with its draw");
        const Shot next = RunFrame();
        check(next.ran[1][3] == 1 && Same(old, next, kLimit, false), "the next frame the old way");
        change(false);
        mp::SetFourViews(false);
        mp::SetFourViews(true);
        if (returns) check(WarmUp() > 0, "they start again with the setting");
    };
    World& plain = *worlds[0];
    World& arrays = *worlds[1];
    World& sr = *worlds[4];
    for (World* w : {&arrays, &sr}) {
        const std::string on = w == &arrays ? " (arrays)" : " (DLSS SR)";
        ends(("A refused shader in the G-buffer" + on).c_str(), *w, [](bool x) { g_extra.refusedG = x; }, true);
        ends(("A refused shader in the live track pass" + on).c_str(), *w, [](bool x) { g_extra.refusedLt = x; }, true);
        ends(("A refused shader in the tail" + on).c_str(), *w, [](bool x) { g_extra.refusedTail = x; }, true);
    }
    ends("A refused shader in the G-buffer (single textures)", plain, [](bool x) { g_extra.refusedG = x; }, true);
    ends("A shader that reads the G-buffer in the G-buffer pass", arrays, [](bool x) { g_extra.selfRead = x; }, true);
    for (World* w : {&plain, &arrays, &sr})
        ends("A draw into a target of another size in the live track pass", *w, [](bool x) { g_extra.ltDraw = x; }, true);

    printf("A target of another size in the live track pass without a draw\n");
    for (World* w : {&plain, &arrays, &sr}) {
        Use(*w);
        MakeFrame(*w, 0);
        g_extra.ltBind = true;
        mp::SetFourViews(false);
        RunFrame();
        const Shot old = RunFrame();
        mp::SetFourViews(true);
        check(WarmUp() > 0, "the four views start");
        const Shot four = RunFrame();
        check(Drawn(four, 0) && Same(old, four, kLimit, false), "and go on, all views as the old way draws them");
        g_extra.ltBind = false;
    }

    printf("Masks cleared while they are not bound\n");
    for (World* w : {&plain, &arrays, &sr}) {
        Use(*w);
        MakeFrame(*w, 0);
        mp::SetFourViews(false);
        RunFrame();
        const Shot plainMasks = RunFrame();
        g_extra.maskClears = true;
        RunFrame();
        const Shot old = RunFrame();
        check(Differ(plainMasks.view[1][Mask], old.view[1][Mask], Mask) > 0.05 && Differ(plainMasks.view[1][Rays], old.view[1][Rays], Rays) > 0.05, "the clears change the masks");
        mp::SetFourViews(true);
        check(WarmUp() > 0, "the four views start");
        const Shot four = RunFrame();
        check(Drawn(four, 0) && Same(old, four, kLimit, false), "and go on, all views as the old way draws them");
        g_extra.maskClears = false;
    }

    printf("Switched off: nothing of outer R's stays\n");
    for (World* w : {&plain, &arrays, &sr}) {
        Use(*w);
        MakeFrame(*w, 0);
        mp::SetFourViews(3);
        check(WarmUpForward() > 0, "the forward pass with four views");
        const unsigned held = mp::TestFourGet().held;
        mp::SetFourViews(false);
        RunFrame();
        printf("  textures held %u, then %u\n", held, mp::TestFourGet().held);
        check(held && !mp::TestFourGet().held, "its images are released");
    }

    printf("An exception while a shader is made\n");
    {
        const auto make = [](const char* color) {
            const std::string src = std::string("cbuffer COMMON_BUFFER2 : register(b12) { row_major float4x4 view; };") +
                                    "float4 main(float4 p : SV_Position) : SV_Target { return view[0] * " + color + "; }";
            ComPtr<ID3DBlob> b;
            ComPtr<ID3D11PixelShader> ps;
            if (SUCCEEDED(D3DCompile(src.data(), src.size(), "made", nullptr, nullptr, "main", "ps_5_0", 0, 0, &b, nullptr)))
                g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &ps);
            return ps;
        };
        const ComPtr<ID3D11PixelShader> made[3] = {make("0.25"), make("0.5"), make("0.75")};
        fv::TestSync(false);
        fv::TestMakeFault();
        int n = 0, pending = 1;
        for (; n < 400 && pending; ++n) {
            pending = 0;
            for (const auto& ps : made) pending += fv::Ps(ps.Get(), g_dev.Get()).state == fv::State::Pending;
            Sleep(5);
        }
        int refused = 0, ready = 0;
        for (const auto& ps : made) {
            const fv::Shader& s = fv::Ps(ps.Get(), g_dev.Get());
            refused += s.state == fv::State::Refused;
            ready += s.state == fv::State::Ready;
        }
        printf("  refused %d, ready %d, still pending %d\n", refused, ready, pending);
        check(refused == 1 && ready == 2 && fv::FaultWhy(), "that one is refused, the others are made");
        fv::ResetFault();
        check(!fv::FaultWhy(), "the setting going on again clears it");
        fv::TestSync(true);
    }

    printf("A refused vertex shader at the address of a released one\n");
    {
        const auto compile = [](const char* src) {
            ComPtr<ID3DBlob> b;
            D3DCompile(src, strlen(src), "address", nullptr, nullptr, "main", "vs_5_0", 0, 0, &b, nullptr);
            return b;
        };
        const auto good = compile("float4 main(uint i : SV_VertexID) : SV_Position { return float4(i, 0.5, 0, 1); }");
        const auto bad = compile("cbuffer Own : register(b3) { float4 a; }; float4 main(uint i : SV_VertexID) : SV_Position { return a * i; }");
        std::vector<ComPtr<ID3D11VertexShader>> keep;
        int hits = 0, wrong = 0;
        for (int i = 0; i < 200 && good && bad; ++i) {
            ComPtr<ID3D11VertexShader> a, b;
            g_dev->CreateVertexShader(good->GetBufferPointer(), good->GetBufferSize(), nullptr, &a);
            const void* const at = a.Get();
            const bool known = fv::Vs(a.Get(), g_dev.Get()).state != fv::State::Missing;
            a.Reset();
            g_dev->CreateVertexShader(bad->GetBufferPointer(), bad->GetBufferSize(), nullptr, &b);
            if (known && b.Get() == at) {
                ++hits;
                wrong += fv::Vs(b.Get(), g_dev.Get()).state != fv::State::Missing;
            }
            keep.push_back(b);
        }
        printf("  the address came back %d times, with the old bytecode %d times\n", hits, wrong);
        check(hits > 0 && !wrong, "it is not taken for the released one");
    }

    printf("The forward pass without the clouds\n");
    {
        Use(arrays);
        MakeFrame(arrays, 0);
        g_extra.clouds = false;
        mp::SetFourViews(false);
        RunFrame();
        const Shot old = RunFrame();
        mp::SetFourViews(true);
        check(WarmUp() > 0, "the four views start");
        const Shot four = RunFrame();
        check(Drawn(four, 0) && Same(old, four, kLimit, false) && mp::TestFourGet().stops == 0, "and go on, all views as the old way draws them");
        g_extra.clouds = true;
    }

    printf("Only watched: all obstacles of one frame\n");
    for (World* w : {&arrays, &sr}) {
        Use(*w);
        MakeFrame(*w, 0);
        mp::SetFourViews(false);
        g_extra.refusedG = g_extra.refusedLt = g_extra.refusedTail = g_extra.selfRead = g_extra.ltDraw = true;
        RunFrame();
        const Shot old = RunFrame();
        mp::SetFourViews(2);
        RunFrame();
        const mp::TestFourState was = mp::TestFourGet();
        check(Same(old, RunFrame(), 0, false, true), "the frame the old way bit for bit");
        const mp::TestFourState now = mp::TestFourGet();
        int kinds = 0;
        for (const auto& b : now.blocks)
            for (const auto& o : was.blocks)
                if (o.text == b.text && b.n > o.n) {
                    ++kinds;
                    if (w == &arrays) printf("    %s\n", b.text.c_str());
                }
        check(kinds == 5 && now.would == was.would && now.frames == was.frames + 1, "all five are counted, the frame is not");
        g_extra = Extra{};
    }

    printf("An obstacle that comes back now and then\n");
    {
        Use(arrays);
        MakeFrame(arrays, 0);
        mp::SetFourViews(false);
        mp::SetFourViews(true);
        g_noImages = true;
        bool again = WarmUp() > 0;
        int waits[7] = {};
        for (int& n : waits) {
            g_extra.refusedG = true;
            RunFrame();
            g_extra.refusedG = false;
            n = again ? WarmUp(2000) : 0;
            again = again && n > 0;
        }
        g_noImages = false;
        printf("  frames until they went on: %d %d %d %d %d %d %d\n", waits[0], waits[1], waits[2], waits[3], waits[4], waits[5], waits[6]);
        check(again && waits[0] < 80 && waits[6] > waits[0], "they start again after each stop, later each time");
    }

    printf("A shader that is not ready yet\n");
    {
        Use(arrays);
        MakeFrame(arrays, 0);
        mp::SetFourViews(false);
        g_extra.newShader = true;
        RunFrame();
        const Shot old = RunFrame();
        g_extra.newShader = false;
        mp::SetFourViews(true);
        check(WarmUp() > 0, "the four views start");
        fv::TestSync(false);
        fv::TestAhead(false);  // as in a frame that draws a shader the game has just made
        g_extra.newShader = true;
        const Shot first = RunFrame();
        printf("  reason: %s\n", mp::TestFourGet().why.c_str());
        check(first.ran[1][3] == 1 && Same(old, first, kLimit, false), "its first frame the old way, nothing missing");
        int n = 0;
        for (; n < 400; ++n) {
            Sleep(1);
            if (Drawn(RunFrame(), 0)) break;
        }
        check(n < 400 && Same(old, RunFrame(), kLimit, false), "then with the four views again");
        printf("  after %d frames\n", n + 1);
        g_extra.newShader = false;
        fv::TestSync(true);
        fv::TestAhead(true);
    }

    printf("A shader made ahead of its first draw\n");
    {
        Shaders& k = g_s;
        const ComPtr<ID3D11PixelShader> keep = k.gNew;
        ComPtr<ID3DBlob> b;  // other bytecode of the same shader: one the module has not seen
        D3DCompile(kHlsl, sizeof(kHlsl) - 1, "ahead", nullptr, nullptr, "PSNew", "ps_5_0", D3DCOMPILE_SKIP_OPTIMIZATION, 0, &b, nullptr);
        k.gNew.Reset();
        check(b && SUCCEEDED(g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &k.gNew)), "a new shader");
        MakeFrame(arrays, 0);
        mp::SetFourViews(false);
        g_extra.newShader = true;
        RunFrame();
        const Shot old = RunFrame();
        g_extra.newShader = false;
        mp::SetFourViews(true);
        check(WarmUp() > 0, "the four views start");
        fv::TestSync(false);
        int n = 0;
        do {
            RunFrame();
            Sleep(1);
        } while (fv::TestAheadLeft() && ++n < 2000);
        printf("  every shader made after %d frames\n", n + 1);
        check(!fv::TestAheadLeft(), "the worker makes them all while nothing asks for them");
        g_extra.newShader = true;
        const Shot first = RunFrame();
        check(Drawn(first, 0) && Same(old, first, kLimit, false), "the first frame that draws it has the four views, the image as before");
        g_extra.newShader = false;

        std::vector<ComPtr<ID3D11PixelShader>> many;
        for (int i = 0; i < 150; ++i) {
            const std::string src = "cbuffer COMMON_BUFFER2 : register(b12) { row_major float4x4 view; };"
                                    "float4 main(float4 p : SV_Position) : SV_Target { return view[1] * " + std::to_string(i + 2) + ".5; }";
            ComPtr<ID3DBlob> c;
            ComPtr<ID3D11PixelShader> ps;
            if (SUCCEEDED(D3DCompile(src.data(), src.size(), "many", nullptr, nullptr, "main", "ps_5_0", 0, 0, &c, nullptr)))
                g_dev->CreatePixelShader(c->GetBufferPointer(), c->GetBufferSize(), nullptr, &ps);
            many.push_back(ps);
        }
        const auto state = [&](size_t i) { return fv::Ps(many[i].Get(), g_dev.Get()).state; };
        for (int i = 0; i < 4; ++i) fv::MakeAhead(g_ctx.Get());
        for (n = 0; n < 4000 && state(149) == fv::State::Pending; ++n) Sleep(0);
        printf("  the last of 150 asked for by a draw: ready with %zu still to be made\n", fv::TestAheadLeft());
        check(state(149) == fv::State::Ready, "one a draw asks for while it waits is made");
        for (n = 0; n < 2000 && fv::TestAheadLeft(); ++n) Sleep(1);
        size_t ready = 0;
        for (size_t i = 0; i < many.size(); ++i) ready += state(i) == fv::State::Ready;
        check(ready == many.size() && !fv::TestAheadLeft(), "and all the others");
        fv::TestSync(true);
        k.gNew = keep;
    }

    printf("Other sizes while they run\n");
    {
        World other;
        g_oneImage = false;  // the one image is the frame before's, of the other size
        check(MakeWorld(other, Kind::Plain, 400, 336, 272, 224, 400, 336), "targets");
        Use(other);
        MakeFrame(other, 0);
        const Shot a = RunFrame();  // still on: whatever way, nothing may be missing
        mp::SetFourViews(false);
        const Shot old = RunFrame();
        check(Same(old, a, kLimit, false), "the first frame at the new size");
        mp::SetFourViews(true);
        check(WarmUp() > 0, "they start at the new size");
        check(Same(old, RunFrame(), kLimit, false), "all four views");
        mp::SetFourViews(3);
        check(WarmUpForward() > 0, "the forward pass too");
        g_ownForward = true;
        check(Same(old, RunFrame(), kLimit, false), "all four views");
        Use(plain);
        MakeFrame(plain, 0);
        const Shot c = RunFrame();  // still on, at the size before
        g_ownForward = false;
        mp::SetFourViews(false);
        RunFrame();
        const Shot before = RunFrame();
        check(Same(before, c, kLimit, false), "back at the first size: nothing is missing in that frame");
        mp::SetFourViews(3);
        check(WarmUpForward() > 0 && AllFromL(RunFrame()), "and the forward pass goes on");
        mp::SetFourViews(true);
        g_oneImage = true;
        Use(arrays);
        MakeFrame(arrays, 0);
        RunFrame();
    }

    printf("New targets many times\n");
    {
        g_oneImage = false;
        // Four views off: outer's own live track pass, whose last draw runs again on focus's map through views the module keeps.
        mp::SetFourViews(false);
        std::vector<std::unique_ptr<World>> made;
        bool ok = true;
        for (int i = 0; i < 30 && ok; ++i) {
            made.push_back(std::make_unique<World>());
            World& w = *made.back();
            ok = MakeWorld(w, Kind::Plain, 96, 80, 64, 56, 96, 80);
            Use(w);
            MakeFrame(w, 0);
            const Shot s = RunFrame();
            ok = ok && mp::On() && s.focusRan == 0;
            if (!ok) printf("  at change %d\n", i + 1);
        }
        check(ok, "MVR stays on and draws focus");
        g_oneImage = true;
        Use(arrays);
        MakeFrame(arrays, 0);
        RunFrame();  // the one image is the frame before's
    }

    printf("Exceptions in the four views' code\n");
    for (const int draw : {1, 4, 8, 11, 12, 13}) {
        Use(arrays);
        MakeFrame(arrays, 0);
        mp::SetFourViews(false);
        const Shot old = RunFrame();
        mp::SetFourViews(true);
        if (!check(WarmUp() > 0, "the four views start")) break;
        mp::TestFourFault(draw);
        const Shot hit = RunFrame();
        mp::TestFourFault(0);
        printf("  at draw %d: outer R's passes ran %d / %d, reason: %s\n", draw, hit.ran[1][1], hit.ran[1][3], mp::TestFourGet().why.c_str());
        check(mp::On() && hit.ran[1][3] == 1 && Same(old, hit, kLimit, false), "MVR stays on, nothing missing");
    }

    printf("A wrong camera of the right eye\n");
    {
        mp::SetFourViews(false);
        mp::SetFourViews(true);
        check(WarmUp() > 0, "the four views start");
        g_wrongCamera = true;
        int n = 0;
        for (; n < 400 && Drawn(RunFrame(), 0); ++n) {
        }
        printf("  stopped after %d frames: %s\n", n, mp::TestFourGet().why.c_str());
        check(n < 400 && fv::CheckGet().bad > 0, "the check stops them");
        g_wrongCamera = false;
        check(WarmUp(400) > 0, "and a good one lets them start again");
    }
    printf("  %s\n", fv::Describe().c_str());
}

}  // namespace

int RunFourViewsSmoke() {
    bool debugLayer = false;
    if (!OpenSmokeDevice(g_dev, g_ctx, debugLayer)) return 1;
    if (debugLayer) g_dev.As(&g_info);
    if (FAILED(g_ctx.As(&g_c1)) || !qvfr::sunfx::TestInstall(g_dev.Get(), g_ctx.Get()) || !qvfr::mvrvs::TestInstall(g_dev.Get())) {
        printf("Four views: the hooks could not be installed: SKIPPED\n");
        return 0;
    }
    if (qvfr::mvrvs::DeviceApi(g_dev.Get()) != SmokeApi()) {
        printf("Four views: %s\n", g_smokeInstancing ? "FAIL (the graphics card did not get the instanced patch)"
                                                     : "no NVIDIA Multi-View Rendering on this GPU: SKIPPED");
        return g_smokeInstancing ? 1 : 0;
    }
    if (!qvfr::mvrps::TestInstall()) return printf("Four views: FAIL (no pixel shader module)\n"), 1;
    qvfr::mvrvs::TestSetEnabled(true);
    qvfr::mvrps::TestSetEnabled(true);
    if (!MakeShaders()) return printf("Four views: FAIL (shaders)\n"), 1;
    if (!qvfr::ctxhooks::Create(g_ctx.Get(), 33, (void*)D_Om, (void**)&o_om, "OMSetRenderTargets") ||
        !qvfr::ctxhooks::Create(g_ctx.Get(), 50, (void*)D_ClearRtv, (void**)&o_clearRtv, "ClearRenderTargetView") ||
        !qvfr::ctxhooks::Create(g_ctx.Get(), 53, (void*)D_ClearDsv, (void**)&o_clearDsv, "ClearDepthStencilView") ||
        !qvfr::ctxhooks::Create(g_ctx.Get(), 44, (void*)D_Vp, (void**)&o_vp, "RSSetViewports"))
        return printf("Four views: FAIL (context hooks)\n"), 1;
    for (auto* vt : {g_vtLtBuild, g_vtLt, g_vtBuild, g_vtP1, g_vtP3, g_vtSsao, g_vtP2, g_vtP3Build, g_vtTransparent})
        for (int i = 0; i < 32; ++i) vt[i] = (void*)&Finish;
    g_vtLtBuild[0x48 / 8] = (void*)&LtBuildExecute;
    g_vtLt[0x48 / 8] = (void*)&LtExecute;
    g_vtBuild[0x48 / 8] = (void*)&BuildExecute;
    g_vtP1[0x48 / 8] = (void*)&P1Execute;
    g_vtP3[0x48 / 8] = (void*)&P3Execute;
    g_vtTransparent[0x48 / 8] = (void*)&TransparentExecute;
    g_vtSsao[0x48 / 8] = (void*)&SsaoExecute;
    g_vtP2[0x48 / 8] = (void*)&P2Execute;
    g_vtP3Build[0x48 / 8] = (void*)&P3BuildExecute;
    mp::TestSetup(g_ctx.Get(), g_vtP1, g_vtBuild, &CloneOf, &JitterOf);
    mp::SetLiveTrackVtables((uintptr_t)g_vtLt, (uintptr_t)g_vtLtBuild);
    mp::SetLiveTrackMvr(1);
    mp::SetLiveTrackEarly(true);
    mp::SetForward(true);
    mp::TestEarly(g_vtSsao, g_vtP2, g_vtP3);
    mp::SetPhase3BuildVtable((uintptr_t)g_vtP3Build);
    mp::SetForwardRenderVtable((uintptr_t)g_vtTransparent);
    mp::TestFour(&Want, &IsScratch);
    mp::TestRight({&WantRight, &RightOf, &SetRight});
    mp::TestDepthBias(0, 0, false);  // the depths as drawn
    mp::TestFourVerify(true);
    mp::SetFourPairs(!g_smokeFourInstances);
    mp::SetNearPlane(0.10002f);  // of MakeFrame's projection
    fv::TestSync(true);

    int fails = 0;
    const auto check = [&](bool ok, const char* what) {
        printf("  %s: %s\n", what, ok ? "OK" : "FAIL");
        fails += !ok;
        return ok;
    };
    // Outer R's depth and focus's are compared as drawn, so a rounded edge may move a pixel.
    const double kLimit = AmdCard() ? 0.015 : 0.012;
    struct Case {
        const char* name;
        Kind kind;
        UINT gw, gh, fw, fh, ow, oh;
        double cant;
        bool ms = false, mapSlices = false;
    };
    const Case cases[] = {{"the game's single textures", Kind::Plain, 480, 400, 320, 272, 480, 400, 0},
                          {"arrays of four slices", Kind::Arrays, 480, 400, 320, 272, 480, 400, 0},
                          {"arrays, displays turned outwards", Kind::Arrays, 480, 400, 320, 272, 480, 400, 0.08},
                          {"arrays, the forward pass multisampled", Kind::Arrays, 480, 400, 320, 272, 480, 400, 0, true},
                          {"DLSS SR, outer 60%, focus 80%", Kind::Sr, 480, 400, 384, 320, 288, 240, 0},
                          {"DLSS SR, outer larger than focus", Kind::Sr, 480, 400, 240, 200, 336, 280, 0},
                          {"DLSS SR, focus's live track maps and scene clones in arrays", Kind::Sr, 480, 400, 384, 320, 288, 240, 0, false, true},
                          {"arrays, focus at the game's size too", Kind::Arrays, 480, 400, 480, 400, 480, 400, 0}};
    const bool stops = strstr(g_smokePart, "stops") || !strcmp(g_smokePart, "displays") || !strcmp(g_smokePart, "velocity") || !strcmp(g_smokePart, "pairs");
    std::vector<std::unique_ptr<World>> worlds;
    for (const Case& k : cases) {
        printf("%s\n", k.name);
        worlds.push_back(std::make_unique<World>());
        World& w = *worlds.back();
        if (!check(MakeWorld(w, k.kind, k.gw, k.gh, k.fw, k.fh, k.ow, k.oh, k.ms, k.mapSlices), "targets")) return 1;
        if (stops || (*g_smokePart && strcmp(g_smokePart, "images") && !strstr(k.name, g_smokePart))) continue;
        Use(w);
        MakeFrame(w, k.cant);
        g_oneImage = k.cant == 0;  // as quad sets it: only for eyes that look the same way
        mp::SetFourViews(false);
        RunFrame();
        const Shot old = RunFrame();
        if (!check(Drawn(old, 1), "the old way runs every task of outer R and none of focus's G-buffer")) printf("  %s\n", mp::TestLiveGet().why.c_str());
        check(Differ(old.view[0][Color], old.view[1][Color], Color) > 0.05 && Differ(old.view[2][Color], old.view[3][Color], Color) > 0.05 &&
                  Differ(old.view[0][LtMap], old.view[1][LtMap], LtMap) > 0.05 && Differ(old.view[0][Rays], old.view[1][Rays], Rays) > 0.02,
              "the eyes' images differ");
        mp::SetFourViews(2);
        {
            const mp::TestFourState was = mp::TestFourGet();
            RunFrame();
            bool same = true;
            for (int i = 0; i < 12; ++i) same = same && (i > 1 ? true : Same(old, RunFrame(), 0, false, true));
            g_noImages = true;
            for (int i = 0; i < 12; ++i) same = Drawn(RunFrame(), 1) && same;
            g_noImages = false;
            const mp::TestFourState now = mp::TestFourGet();
            check(same && now.ran == was.ran, "only watched: every frame the old way bit for bit");
            printf("  %llu of %llu watched frames could have had the four views%s%s\n", now.would - was.would, now.frames - was.frames,
                   now.why.empty() ? "" : "; ", now.why.c_str());
            check(now.would > was.would && now.blocks.empty(), "and no obstacle is found");
            for (const auto& b : now.blocks) printf("    %s\n", b.text.c_str());
        }
        mp::SetFourViews(true);
        const int warm = WarmUp();
        const mp::TestFourState st = mp::TestFourGet();
        printf("  outer R from outer L's passes from frame %d on (stops %u%s%s)\n", warm, st.stops, warm ? "" : "; ", warm ? "" : st.why.c_str());
        if (!check(warm > 0, "the four views start")) continue;
        const Shot four = RunFrame();
        check(Drawn(four, 0), "outer R's recording and rendering are skipped");
        const auto byMvr = [&](const mp::TestFourState& a, const mp::TestFourState& b) {  // its draws from a to b
            printf("    draws by MVR %llu, by four instances %llu\n", b.pairDraws - a.pairDraws, b.pairNot - a.pairNot);
            const bool can = !g_smokeInstancing && !g_smokeFourInstances;  // the overlay goes out by four instances
            check(can ? b.pairDraws > a.pairDraws && (b.pairNot - a.pairNot) * 10 < b.pairDraws - a.pairDraws : b.pairDraws == a.pairDraws, can ? "focus by MVR" : "no MVR here");
        };
        byMvr(st, mp::TestFourGet());
        check(Same(old, four, kLimit, true), "all four views as the old way draws them");
        const mp::TestFourState now = mp::TestFourGet();
        check(now.lit == st.lit && now.fwdDraws == st.fwdDraws && std::none_of(std::begin(w.want), std::end(w.want), [](bool x) { return x; }),
              "the forward pass is left alone, no copies of outer R's own asked for");
        check(now.draws > st.draws && now.ltDraws > st.ltDraws && now.tailDraws > st.tailDraws && now.sunDraws == st.sunDraws + 2,
              "draws counted (views, live track, masks, two of the sun)");
        mp::SetFourViews(false);
        check(Same(old, RunFrame(), 0, false, true), "off again: the old way bit for bit");
        mp::TestDepthBias(-1, 0, false);
        g_gameDepth = true;
        RunFrame();
        const Shot oldDepth = RunFrame();
        mp::SetFourViews(true);
        if (check(WarmUp() > 0, "the depths as in the game: the four views start")) {
            const Shot fourDepth = RunFrame();
            printf("    outer R  forward        %.3f%% of the pixels\n", 100 * Differ(oldDepth.view[1][Fwd], fourDepth.view[1][Fwd], Fwd));
            check(Drawn(fourDepth, 0) && Same(oldDepth, fourDepth, kLimit, false), "all four views, the forward pass of outer R too");
        }
        g_gameDepth = false;
        mp::TestDepthBias(0, 0, false);
        mp::SetFourViews(4);
        {
            const mp::TestFourState was = mp::TestFourGet();
            RunFrame();
            bool same = true;
            std::fill(std::begin(w.want), std::end(w.want), false);
            for (int i = 0; i < 6; ++i) same = same && (i > 1 ? Drawn(RunFrame(), 1) : Same(old, RunFrame(), 0, false, true));
            const mp::TestFourState seen = mp::TestFourGet();
            check(same && seen.ran == was.ran && seen.fwd == was.fwd && seen.lit == was.lit && std::none_of(std::begin(w.want), std::end(w.want), [](bool x) { return x; }),
                  "the forward pass only watched too: the old way bit for bit, no copies of outer R's own asked for");
            printf("  %llu of %llu watched frames could have had the forward pass too; lights %llu draws, %llu write depth%s%s\n", seen.fwdWould - was.fwdWould,
                   seen.frames - was.frames, seen.litDraws - was.litDraws, seen.litWrites - was.litWrites, seen.fwdWhy.empty() ? "" : "; ", seen.fwdWhy.c_str());
            check(seen.fwdWould > was.fwdWould && seen.litDraws > was.litDraws && seen.litWrites == was.litWrites && seen.effectsIn == was.effectsIn && seen.blocks.empty(),
                  "and no obstacle is found");
            for (const auto& b : seen.blocks) printf("    %s\n", b.text.c_str());
        }
        // The forward pass too: outer R's SSAO and lights run in outer L's group. One set of matrices draws all, so the depths
        // need nothing behind them and every image compares.
        mp::SetFourViews(false);
        mp::TestDepthBias(0, 0, false);
        g_gameDepth = false;
        mp::SetFourViews(3);
        const mp::TestFourState st0 = mp::TestFourGet();
        const int warmF = WarmUpForward();
        printf("  outer R's forward pass from outer L's from frame %d on%s%s\n", warmF, warmF ? "" : "; ", warmF ? "" : mp::TestFourGet().fwdWhy.c_str());
        g_ownForward = true;
        if (check(warmF > 0, "the forward pass too")) {
            const Shot all = RunFrame();
            const mp::TestFourState st1 = mp::TestFourGet();
            check(AllFromL(all), "outer R's SSAO, lights and forward pass are skipped");
            byMvr(st0, st1);
            check(Same(old, all, kLimit, true), "all four views as the old way draws them");
            const mp::TestLiveState live = mp::TestLiveGet();
            printf("  outer R's transparent objects: copies kept %u, depth back skipped %u, out skipped %u\n", live.transparentKept,
                   live.transparentBackSkips, live.transparentOutSkips);
            check(k.ms || live.transparentKept >= (k.kind == Kind::Sr ? 4u : 3u), "outer R's transparent objects without a copy in");
            check(st1.fwd > st0.fwd && st1.fwdDraws > st0.fwdDraws && !st1.fwdStops && st1.litGiven == st0.litGiven, "counted, without a stop");
        }
        g_ownForward = false;
        mp::SetFourViews(false);
        check(Same(old, RunFrame(), 0, false, true), "off again: the old way bit for bit");
    }

    if (!*g_smokePart || !strcmp(g_smokePart, "images")) {
        // The setting stays on; every change makes the clones again, focus R's too.
        printf("DLAA and DLSS SR in turns while the four views run\n");
        World* const turn[2] = {worlds[1].get(), worlds[6].get()};
        Shot old[2];
        mp::TestDepthBias(0, 0, false);
        for (int i = 0; i < 2; ++i) {
            Use(*turn[i]);
            MakeFrame(*turn[i], 0);
            mp::SetFourViews(false);
            RunFrame();
            old[i] = RunFrame();
        }
        mp::SetFourViews(3);
        g_ownForward = true;
        for (int i = 0; i < 5; ++i) {
            World& w = *turn[i % 2];
            Use(w);
            MakeFrame(w, 0);
            const int warm = WarmUpForward();
            printf("  %s: outer R from outer L's passes from frame %d on%s%s\n", i % 2 ? "DLSS SR" : "DLAA", warm, warm ? "" : "; ",
                   warm ? "" : mp::TestFourGet().why.c_str());
            if (check(warm > 0, "both passes go on")) check(Same(old[i % 2], RunFrame(), kLimit, false), "all four views as the old way draws them");
        }
        g_ownForward = false;
        mp::SetFourViews(false);
        // Without the four views: the maps in the arrays give focus the picture the single ones do.
        Shot sr[2];
        for (int i = 0; i < 2; ++i) {
            World& w = *worlds[i ? 6 : 4];
            Use(w);
            MakeFrame(w, 0);
            RunFrame();
            sr[i] = RunFrame();
        }
        check(Same(sr[0], sr[1], 0, false, true), "DLSS SR the old way: maps in arrays and single ones give the same pictures");
    }
    if (!*g_smokePart || !strcmp(g_smokePart, "velocity")) RunVelocity(check, worlds);
    if (!*g_smokePart || !strcmp(g_smokePart, "displays")) RunDisplays(check, worlds, kLimit);
    if (!*g_smokePart || !strcmp(g_smokePart, "pairs")) RunPairs(check, worlds, kLimit);
    if (!*g_smokePart || !strcmp(g_smokePart, "forward-stops")) RunForwardStops(check, worlds, kLimit);
    if (!*g_smokePart || !strcmp(g_smokePart, "stops")) RunStops(check, worlds, kLimit);


    {
        const mp::TestFourState st = mp::TestFourGet();
        printf("  %llu draws with several views checked against the state bound, %llu differ\n", st.verified, st.mismatched);
        check(st.verified && !st.mismatched, "every draw goes out with the state the module bound");
        check(mp::On(), "MVR is still on");
    }
    if (g_info) {
        ReadMessages();
        printf("  debug layer: %u warnings, %u expected linkage reports\n", g_warnings, g_linkage);
        check(!g_warnings, "the debug layer has no warnings");
    }
    mp::SetFourViews(4);
    RunFrame();
    mp::LogStats(true);
    mp::SetFourViews(false);
    mp::Shutdown();
    printf("Four views: %s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
