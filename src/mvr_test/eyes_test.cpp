// qvfr_mvr_test --four-views with a folder of compiled shaders: the patches that draw outer and focus of both eyes in one
// draw (MvrVsPatchOptions::eyes, MvrPsPatchOptions::eyes), on every NVIDIA and AMD card of the computer.
//
// RunEyesVsDir: every vertex shader over vertices and constants shaped like the game's, its outputs read back with stream
// output. The reference is the original shader with each eye's own constants. Outer L must be equal bit by bit, focus L too
// but for the position; outer R and focus R are made from the left eye's constants, so their error is measured.
//
// RunEyesPsDir: every pixel shader over random inputs, textures and constants. The reference is the original shader with
// the view's own constants, screen textures and screen inputs. All four views must be equal bit by bit. A shader the patch
// calls right for every view is drawn with each view's constants and textures as well.
//
// RunEyesPairs: the pairs of a frame, a list of lines "pass vertex-shader pixel-shader draws". One pass with four views
// against two passes with today's patches for two views, the second with the right eye's constants. It says how many of
// the frame's draws the patches take.
//
// RunEyesCase: a pixel shader written here with everything the patch changes, against one that does the same by itself. It
// covers the scale of the screen UV, which the original shaders of a folder cannot be drawn with.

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
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "dxbc.h"
#include "mvr_eyes.h"
#include "mvr_patch.h"
#include "mvr_ps_patch.h"
#include "test_device.h"
#include "tokens.h"

using Microsoft::WRL::ComPtr;
using namespace qvfr::dxbc;

namespace {

using Bytes = std::vector<uint8_t>;
using Signature = std::vector<SigElement>;

void Out(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
}

struct Random {
    uint32_t seed = 12345;
    float operator()() { return static_cast<float>((seed = seed * 1664525u + 1013904223u) >> 8) / 16777216.0f; }
};

constexpr UINT kPatchSlot = 3, kTexBase = 21;
constexpr const char* kScreenTextures[] = {"globalTexture0", "globalTexture1", "globalTexture2",
                                           "globalTexture3", "globalTexture4", "GLOBAL_liveTrackTextureMap_tex"};
constexpr UINT kScreenCount = static_cast<UINT>(std::size(kScreenTextures));  // as the proxy patches them
constexpr uint32_t kOuterL = 0, kOuterR = 1, kFocusL = 2, kFocusR = 3;
constexpr UINT kCbBytes = 65536;
constexpr UINT kObjectSlot = 13, kCameraSlot = 12, kInstanceSlot = 2, kBoneSlot = 1;
constexpr uint32_t kVertexKey = 0x6ED5DEAD;  // the constant the game's vertex shaders decrypt a position with

struct M4 {
    double m[4][4] = {};
};
M4 Mul(const M4& a, const M4& b) {
    M4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) r.m[i][j] += a.m[i][k] * b.m[k][j];
    return r;
}
M4 Rotation(double yaw, double pitch, double roll) {
    const double cy = cos(yaw), sy = sin(yaw), cp = cos(pitch), sp = sin(pitch), cr = cos(roll), sr = sin(roll);
    const M4 y = {{{cy, 0, -sy, 0}, {0, 1, 0, 0}, {sy, 0, cy, 0}, {0, 0, 0, 1}}};
    const M4 p = {{{1, 0, 0, 0}, {0, cp, sp, 0}, {0, -sp, cp, 0}, {0, 0, 0, 1}}};
    const M4 r = {{{cr, sr, 0, 0}, {-sr, cr, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}};
    return Mul(Mul(r, p), y);
}
// The inverse of a rotation and an offset (of `scale` times a rotation).
M4 InverseRigid(const M4& a, double scale = 1) {
    M4 r;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) r.m[i][j] = a.m[j][i] / (scale * scale);
    for (int j = 0; j < 3; ++j)
        for (int k = 0; k < 3; ++k) r.m[3][j] -= a.m[3][k] * r.m[k][j];
    r.m[3][3] = 1;
    return r;
}
M4 InverseProjection(const M4& p) {
    M4 r;
    r.m[0][0] = 1 / p.m[0][0];
    r.m[1][1] = 1 / p.m[1][1];
    r.m[2][3] = 1 / p.m[3][2];
    r.m[3][0] = -p.m[2][0] / p.m[0][0];
    r.m[3][1] = -p.m[2][1] / p.m[1][1];
    r.m[3][2] = 1;
    r.m[3][3] = -p.m[2][2] / p.m[3][2];
    return r;
}
void Store(const M4& a, float* f) {
    for (int i = 0; i < 16; ++i) f[i] = static_cast<float>(a.m[i / 4][i % 4]);
}

// The game's matrices are floats, and the others are made from them.
M4 Rounded(const M4& a) {
    M4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) r.m[i][j] = static_cast<float>(a.m[i][j]);
    return r;
}

// Where the object stands and how the eyes look.
struct Placement {
    const char* name;
    double distance, scale;
    double cant;  // each display turned outwards, radians
};
constexpr Placement kPlacements[] = {
    {"near", 1.2, 0.5, 0}, {"middle", 14, 3, 0}, {"far", 700, 150, 0}, {"middle, canted displays", 14, 3, 0.09}};

// The constants of one object in both eyes, laid out like the game's buffers: the other values are random, the same in
// both eyes.
struct EyeScene {
    std::vector<float> slots[2][14];
    EyeMatrices matrices = {};
    float focus[2][4][4] = {};  // per eye: outer's clip space to focus's

    float* At(int eye, UINT slot, UINT byte) { return &slots[eye][slot][byte / 4]; }

    EyeScene(const Placement& place, UINT width, UINT height, uint32_t seed) {
        Random rnd{seed};
        for (UINT s = 0; s < 14; ++s) {
            slots[0][s].resize(kCbBytes / 4);
            for (float& x : slots[0][s]) x = 0.05f + 0.95f * rnd();
            slots[1][s] = slots[0][s];
        }
        // The head in the world, the eyes 60.5 mm apart.
        M4 head = Rotation(0.7, -0.12, 0.05);
        const double at[3] = {-393.061, 12.43, 268.3};
        for (int j = 0; j < 3; ++j) head.m[3][j] = at[j];
        M4 object = Rotation(rnd() * 6.0, rnd() * 1.0, rnd() * 1.0);
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) object.m[i][j] *= place.scale;
        const double local[4] = {0.05 * place.distance, -0.08 * place.distance, place.distance, 1};
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 4; ++k) object.m[3][j] += local[k] * head.m[k][j];
        object = Rounded(object);
        M4 view[2], proj[2];
        for (int e = 0; e < 2; ++e) {
            M4 eye = Rotation(e ? place.cant : -place.cant, 0, 0);
            eye.m[3][0] = e ? 0.03025 : -0.03025;
            const M4 eyeWorld = Mul(eye, head);
            view[e] = Rounded(InverseRigid(eyeWorld));
            proj[e] = {{{0.8054, 0, 0, 0}, {0, 0.9651, 0, 0}, {e ? -0.0891 : 0.0892, 0.021, 1.0000025, 1}, {0, 0, -0.070000175, 0}}};
            proj[e] = Rounded(proj[e]);
            const M4 worldView = Mul(object, view[e]);
            Store(Mul(worldView, proj[e]), At(e, kObjectSlot, 0));
            memcpy(At(e, kObjectSlot, 64), &kVertexKey, 4);
            Store(object, At(e, kObjectSlot, 80));
            Store(worldView, At(e, kObjectSlot, 144));
            Store(InverseRigid(object, place.scale), At(e, kObjectSlot, 208));
            const M4 viewProj = Mul(view[e], proj[e]);
            Store(view[e], At(e, kCameraSlot, 0));
            Store(eyeWorld, At(e, kCameraSlot, 64));
            Store(proj[e], At(e, kCameraSlot, 128));
            Store(viewProj, At(e, kCameraSlot, 192));
            Store(Mul(InverseProjection(proj[e]), eyeWorld), At(e, kCameraSlot, 256));
            for (int j = 0; j < 3; ++j) *At(e, kCameraSlot, 736 + 4 * j) = static_cast<float>(eyeWorld.m[3][j]);
            SetScreen(At(e, kCameraSlot, 0), width, height);
            for (UINT i = 0; i < 40; ++i) {  // instance matrices: near the object
                M4 inst = Rotation(i * 0.7, 0, 0);
                for (int j = 0; j < 3; ++j) inst.m[3][j] = object.m[3][j] + 0.1 * place.scale * sin(i * 1.7 + j);
                float* f = At(e, kInstanceSlot, 64 * i);
                const float keep[4] = {f[3], f[7], f[11], f[15]};
                Store(inst, f);
                for (int j = 0; j < 4; ++j) f[4 * j + 3] = keep[j];
            }
            for (UINT i = 0; i < 80; ++i) {  // bones: 3 x 4, near the identity
                float* f = At(e, kBoneSlot, 48 * i);
                for (int j = 0; j < 12; ++j) f[j] = (j % 5 == 0 ? 1.0f : 0.0f) + 0.2f * (slots[0][5][i * 12 + j] - 0.5f);
            }
            const float f[16] = {2.5f, 0, 0, e ? -0.2f : 0.2f, 0, 2.5f, 0, -0.1f, 0, 0, 1, 0, 0, 0, 0, 1};
            memcpy(focus[e], f, sizeof(f));
        }
        made = MakeEyeMatrices(At(0, kCameraSlot, 0), At(0, kCameraSlot, 128), At(1, kCameraSlot, 0), At(1, kCameraSlot, 128),
                               matrices);
    }
    bool made = false;

    static void SetScreen(float* camera, UINT w, UINT h) {
        const float fw = static_cast<float>(w), fh = static_cast<float>(h);
        const float screen[4] = {1, 1, 1 / fw, 1 / fh}, viewport[4] = {fw, fh, fw, fh};
        memcpy(camera + 96, screen, 16);
        memcpy(camera + 116, viewport, 16);
        camera[103] = 28000;  // frustumDimensions.w
    }

    void CameraRows(float* rows) {  // the right eye's
        memcpy(rows, At(1, kCameraSlot, 0), kEyeCameraPos * 16);
        memcpy(rows + kEyeCameraPos * 4, At(1, kCameraSlot, 736), 12);
    }
    std::vector<float> VsRows(const MvrVsPatchOptions& opt, bool on) {
        std::vector<float> r(opt.Rows() * 4);
        auto put = [&](uint32_t row, const float* f, uint32_t rows) { memcpy(&r[row * 4], f, rows * 16); };
        put(opt.EyeClipRow(), matrices.clip[0], 4);
        put(4 * (kFocusL - 1), focus[0][0], 4);
        put(4 * (kFocusR - 1), focus[1][0], 4);
        const uint32_t key[4] = {on ? kMvrVsMagic : 0, kOuterR, kFocusL, kFocusR};
        memcpy(&r[opt.ViewKeyRow() * 4], key, 16);
        put(opt.EyeClipOffsetRow(), matrices.clipOffset, 1);
        put(opt.EyeViewRow(), matrices.view[0], 3);
        CameraRows(&r[opt.EyeCameraRow() * 4]);
        return r;
    }
};

// A view's rows in the pixel shader's buffer.
struct ViewRows {
    float so[4] = {1, 1, 0, 0}, scale[4] = {1, 1, 1, 1}, viewport[4] = {}, screen[4] = {};
    ViewRows(UINT w, UINT h) {
        float c[128] = {};
        EyeScene::SetScreen(c, w, h);
        memcpy(viewport, c + 116, 16);
        memcpy(screen, c + 96, 16);
    }
};
std::vector<float> PsRows(EyeScene& s, const ViewRows (&v)[kEyeViews], bool on) {
    std::vector<float> r(kMvrPsEyesRows * 4);
    const uint32_t key[4] = {on ? kMvrPsMagic : 0};
    memcpy(&r[kMvrPsEyesKeyRow * 4], key, 16);
    for (uint32_t i = 1; i < kEyeViews; ++i) memcpy(&r[MvrPsEyesViewRow(i) * 4], &v[i], sizeof(ViewRows));
    s.CameraRows(&r[kMvrPsEyesCameraRow * 4]);
    return r;
}
static_assert(sizeof(ViewRows) == 64);

ComPtr<ID3D11Buffer> MakeBuffer(ID3D11Device* dev, size_t bytes, UINT bind, const void* init) {
    const CD3D11_BUFFER_DESC d(static_cast<UINT>(bytes), bind);
    const D3D11_SUBRESOURCE_DATA sd = {init, 0, 0};
    ComPtr<ID3D11Buffer> b;
    dev->CreateBuffer(&d, init ? &sd : nullptr, &b);
    return b;
}
ComPtr<ID3D11Buffer> MakeRows(ID3D11Device* dev, const std::vector<float>& r) {
    return MakeBuffer(dev, r.size() * 4, D3D11_BIND_CONSTANT_BUFFER, r.data());
}

// A scene's buffers on the card, per eye.
struct SceneBuffers {
    ComPtr<ID3D11Buffer> cb[2][14];
    SceneBuffers(ID3D11Device* dev, EyeScene& s) {
        for (int e = 0; e < 2; ++e)
            for (UINT i = 0; i < 14; ++i)
                cb[e][i] = MakeBuffer(dev, kCbBytes, D3D11_BIND_CONSTANT_BUFFER, s.slots[e][i].data());
    }
    void Get(int eye, ID3D11Buffer* (&b)[14]) const {
        for (UINT i = 0; i < 14; ++i) b[i] = cb[eye][i].Get();
    }
};

Bytes ReadFile(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

Signature ReadSig(const Bytes& code, const char* cc) {
    std::vector<Chunk> chunks;
    Signature sig;
    std::string err;
    if (!Parse(code.data(), code.size(), chunks, &err)) return sig;
    if (const Chunk* c = Find(chunks, FourCC(cc[0], cc[1], cc[2], cc[3]))) ReadSignature(*c, sig, &err);
    return sig;
}

// The textures and samplers a shader declares, and the names of its textures.
struct Bindings {
    struct Tex {
        uint32_t reg, dim, type;  // D3D11_SB_RESOURCE_DIMENSION, D3D11_SB_RESOURCE_RETURN_TYPE
        bool compared = false;
        int screen = -1;  // of kScreenTextures
    };
    std::vector<Tex> textures;
    uint32_t comparison = 0;  // sampler slots

    explicit Bindings(const Bytes& code) {
        std::vector<Chunk> chunks;
        std::string err;
        if (!Parse(code.data(), code.size(), chunks, &err)) return;
        const Chunk* shex = Find(chunks, FourCC('S', 'H', 'E', 'X'));
        if (!shex) shex = Find(chunks, FourCC('S', 'H', 'D', 'R'));
        if (!shex) return;
        std::vector<uint32_t> t(shex->data.size() / 4);
        memcpy(t.data(), shex->data.data(), t.size() * 4);
        for (size_t pc = 2; pc < t.size();) {
            const uint32_t op = tokens::Opcode(t[pc]), len = tokens::InstrLength(&t[pc], t.size() - pc);
            if (!len) break;
            if (op == tokens::kOpDclResource) textures.push_back({t[pc + 2], (t[pc] >> 11) & 0x1F, t[pc + 3] & 0xF});
            if (op == 0x5A && ((t[pc] >> 11) & 0xF) == 1) comparison |= 1u << t[pc + 2];  // dcl_sampler
            if (op == 0x46 || op == 0x47 || op == tokens::kOpGather4C || op == tokens::kOpGather4PoC) {
                std::vector<tokens::Operand> ops;
                tokens::OperandParser p;
                if (tokens::ParseInstruction({t.begin() + pc, t.begin() + pc + len}, ops, p))
                    for (const auto& o : ops)
                        for (Tex& x : textures) x.compared = x.compared || (o.type == tokens::kOperandResource && o.index == x.reg);
            }
            pc += len;
        }
        const Chunk* rdef = Find(chunks, FourCC('R', 'D', 'E', 'F'));
        if (!rdef) return;
        const auto& d = rdef->data;
        auto u32 = [&](size_t at) {
            uint32_t v = 0;
            if (at + 4 <= d.size()) memcpy(&v, &d[at], 4);
            return v;
        };
        for (uint32_t i = 0; i < u32(8); ++i) {
            const size_t b = u32(12) + 32 * i;
            const char* name = reinterpret_cast<const char*>(d.data()) + u32(b);
            for (int k = 0; k < static_cast<int>(kScreenCount); ++k)
                for (Tex& x : textures)
                    if (u32(b + 4) == tokens::kSitTexture && !strcmp(name, kScreenTextures[k]) && x.reg == u32(b + 20)) x.screen = k;
        }
    }
};

// Random textures of every kind the shaders declare: one per slot, and per view one for each screen texture.
class Textures {
public:
    bool Make(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
        dev_ = dev, ctx_ = ctx;
        ComPtr<ID3DBlob> code, err;
        const char* fill =
            "cbuffer S : register(b0) { float seed; };\n"
            "float4 main(float4 p : SV_Position, uint s : SV_SampleIndex) : SV_Target {\n"
            "  return frac(sin(dot(float4(floor(p.xy), s, seed), float4(12.9898, 78.233, 37.719, 9.17)) + float4(0, 1, 2, 3)) * 437.5453); }\n";
        const char* quad = "float4 main(uint i : SV_VertexID) : SV_Position { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0.5, 1); }\n";
        if (FAILED(D3DCompile(fill, strlen(fill), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &code, &err)) ||
            FAILED(dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &fill_)) ||
            FAILED(D3DCompile(quad, strlen(quad), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &code, &err)) ||
            FAILED(dev->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &quad_)))
            return false;
        CD3D11_SAMPLER_DESC sd{CD3D11_DEFAULT()};
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        dev->CreateSamplerState(&sd, &sampler_);
        sd.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
        sd.ComparisonFunc = D3D11_COMPARISON_LESS;
        dev->CreateSamplerState(&sd, &compare_);
        return sampler_ && compare_;
    }

    // The texture of one declaration, null: a kind this test does not make. id: which content.
    ID3D11ShaderResourceView* Get(const Bindings::Tex& t, uint32_t id) {
        auto& v = made_[{t.dim, t.type, t.compared, id}];
        if (!v) v = MakeTexture(t, id);
        return v.Get();
    }
    // For the pixel (or vertex) shader: its textures as view `view` has them. patchViews: the screen textures of the other
    // views in the patch's slots, `extraViews` of them.
    bool Bind(const Bindings& b, bool pixel, const uint32_t (&views)[kEyeViews], uint32_t extraViews) {
        ID3D11ShaderResourceView* srv[64] = {};
        ID3D11SamplerState* smp[16];
        bool ok = true;
        for (const auto& t : b.textures) {
            if (t.reg >= kTexBase) return false;
            srv[t.reg] = Get(t, t.screen >= 0 ? 100 + 10 * views[0] + t.screen : t.reg);
            ok = ok && srv[t.reg];
            for (uint32_t v = 1; v <= extraViews && t.screen >= 0; ++v)
                srv[kTexBase + (v - 1) * kScreenCount + t.screen] = Get(t, 100 + 10 * views[v] + t.screen);
        }
        for (UINT i = 0; i < 16; ++i) smp[i] = b.comparison & (1u << i) ? compare_.Get() : sampler_.Get();
        if (pixel) {
            ctx_->PSSetShaderResources(0, 64, srv);
            ctx_->PSSetSamplers(0, 16, smp);
        } else {
            ctx_->VSSetShaderResources(0, 64, srv);
            ctx_->VSSetSamplers(0, 16, smp);
        }
        return ok;
    }

private:
    ComPtr<ID3D11ShaderResourceView> MakeTexture(const Bindings::Tex& t, uint32_t id) {
        constexpr uint32_t k2d = 3, k2dMs = 4, k3d = 5, kCube = 6;
        const bool isUint = t.type == 4, isSint = t.type == 3;
        const DXGI_FORMAT f = t.compared ? DXGI_FORMAT_R32_FLOAT : isUint ? DXGI_FORMAT_R32G32B32A32_UINT
                              : isSint   ? DXGI_FORMAT_R32G32B32A32_SINT
                                         : DXGI_FORMAT_R32G32B32A32_FLOAT;
        const UINT n = t.dim == k2d || t.dim == k2dMs ? 64 : 16, comps = t.compared ? 1 : 4;
        const UINT depth = t.dim == k3d ? n : t.dim == kCube ? 6 : 1;
        Random rnd{id * 7919 + 17};
        std::vector<float> px(static_cast<size_t>(n) * n * depth * comps);
        for (float& x : px) {
            x = rnd();
            const uint32_t u = static_cast<uint32_t>(x * 65535);
            if (isUint || isSint) memcpy(&x, &u, 4);
        }
        ComPtr<ID3D11ShaderResourceView> v;
        ComPtr<ID3D11Texture2D> tex;
        const UINT pitch = n * comps * 4;
        D3D11_SUBRESOURCE_DATA sd[6];
        for (UINT i = 0; i < 6; ++i) sd[i] = {px.data() + (depth == 6 ? static_cast<size_t>(i) * n * n * comps : 0), pitch, pitch * n};
        if (t.dim == k3d) {
            const CD3D11_TEXTURE3D_DESC d(f, n, n, n, 1);
            ComPtr<ID3D11Texture3D> t3;
            if (SUCCEEDED(dev_->CreateTexture3D(&d, sd, &t3))) dev_->CreateShaderResourceView(t3.Get(), nullptr, &v);
        } else if (t.dim == k2d || t.dim == kCube) {
            const CD3D11_TEXTURE2D_DESC d(f, n, n, depth, 1, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, 1, 0,
                                          t.dim == kCube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0);
            if (SUCCEEDED(dev_->CreateTexture2D(&d, sd, &tex))) dev_->CreateShaderResourceView(tex.Get(), nullptr, &v);
        } else if (t.dim == k2dMs && !isUint && !isSint) {
            const CD3D11_TEXTURE2D_DESC d(f, n, n, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                                          D3D11_USAGE_DEFAULT, 0, 4);
            ComPtr<ID3D11RenderTargetView> rtv;
            if (FAILED(dev_->CreateTexture2D(&d, nullptr, &tex)) || FAILED(dev_->CreateRenderTargetView(tex.Get(), nullptr, &rtv)))
                return v;
            const float seed[4] = {static_cast<float>(id)};
            const auto cb = MakeBuffer(dev_, 16, D3D11_BIND_CONSTANT_BUFFER, seed);
            const CD3D11_VIEWPORT vp(0.0f, 0.0f, static_cast<float>(n), static_cast<float>(n));
            ctx_->ClearState();
            ctx_->RSSetViewports(1, &vp);
            ctx_->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
            ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx_->VSSetShader(quad_.Get(), nullptr, 0);
            ctx_->PSSetShader(fill_.Get(), nullptr, 0);
            ctx_->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
            ctx_->Draw(3, 0);
            dev_->CreateShaderResourceView(tex.Get(), nullptr, &v);
        }
        return v;
    }

    struct Key {
        uint32_t dim, type;
        bool compared;
        uint32_t id;
        auto operator<=>(const Key&) const = default;
    };
    ID3D11Device* dev_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    ComPtr<ID3D11PixelShader> fill_;
    ComPtr<ID3D11VertexShader> quad_;
    ComPtr<ID3D11SamplerState> sampler_, compare_;
    std::map<Key, ComPtr<ID3D11ShaderResourceView>> made_;
};

// The vertices: every input 16 bytes, positions encrypted where the shader takes them as uint.
class Vertices {
public:
    static constexpr UINT kCount = 48, kStride = 512;
    explicit Vertices(ID3D11Device* dev) : dev_(dev) {
        Random rnd;
        floats_.resize(kCount * kStride / 4);
        for (float& x : floats_) x = rnd() * 2 - 1;
        std::vector<uint32_t> u(floats_.size()), p(floats_.size());
        for (uint32_t& x : u) x = static_cast<uint32_t>(rnd() * 4);
        for (UINT v = 0; v < kCount; ++v)
            for (UINT i = 0; i < kStride / 4; ++i) {
                uint32_t& x = p[v * kStride / 4 + i];
                memcpy(&x, &floats_[v * kStride / 4 + i], 4);
                if (i % 4 == 0) x ^= v % 32 ? (v << v % 32) | (v >> (32 - v % 32)) : v;
            }
        vb_[0] = MakeBuffer(dev, floats_.size() * 4, D3D11_BIND_VERTEX_BUFFER, floats_.data());
        vb_[1] = MakeBuffer(dev, u.size() * 4, D3D11_BIND_VERTEX_BUFFER, u.data());
        vb_[2] = MakeBuffer(dev, p.size() * 4, D3D11_BIND_VERTEX_BUFFER, p.data());
    }
    bool Bind(ID3D11DeviceContext* ctx, const Bytes& code, const Signature& inputs) {
        std::vector<D3D11_INPUT_ELEMENT_DESC> ie;
        for (const auto& e : inputs) {
            if (e.systemValue) continue;
            const bool isFloat = e.componentType == 3, position = !isFloat && e.name == "POSITION";
            ie.push_back({e.name.c_str(), e.semanticIndex,
                          isFloat                ? DXGI_FORMAT_R32G32B32A32_FLOAT
                          : e.componentType == 1 ? DXGI_FORMAT_R32G32B32A32_UINT
                                                 : DXGI_FORMAT_R32G32B32A32_SINT,
                          isFloat ? 0u : position ? 2u : 1u, static_cast<UINT>(ie.size() * 16), D3D11_INPUT_PER_VERTEX_DATA, 0});
        }
        ComPtr<ID3D11InputLayout> layout;
        if (!ie.empty() &&
            FAILED(dev_->CreateInputLayout(ie.data(), static_cast<UINT>(ie.size()), code.data(), code.size(), &layout)))
            return false;
        ID3D11Buffer* vb[3] = {vb_[0].Get(), vb_[1].Get(), vb_[2].Get()};
        const UINT strides[3] = {kStride, kStride, kStride}, offsets[3] = {};
        ctx->IASetVertexBuffers(0, 3, vb, strides, offsets);
        ctx->IASetInputLayout(layout.Get());
        return true;
    }

private:
    ID3D11Device* dev_;
    std::vector<float> floats_;
    ComPtr<ID3D11Buffer> vb_[3];
};

MvrVsPatchOptions EyesVsOptions() {
    MvrVsPatchOptions opt;
    opt.api = MvrApi::Instanced;
    opt.cbSlot = kPatchSlot;
    opt.extraViews = kEyeViews - 1;
    opt.eyes = true;
    return opt;
}
MvrPsPatchOptions EyesPsOptions(bool eyes = true) {
    MvrPsPatchOptions opt;
    opt.cbSlot = kPatchSlot;
    opt.texBase = kTexBase;
    opt.screenTextures.assign(std::begin(kScreenTextures), std::end(kScreenTextures));
    opt.viewInput = true;
    opt.eyes = eyes;
    return opt;
}

struct Errors {
    std::vector<float> v;
    void Add(double x) { v.push_back(static_cast<float>(x)); }
    double Quantile(double q) {
        if (v.empty()) return 0;
        const size_t k = std::min(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size())));
        std::nth_element(v.begin(), v.begin() + static_cast<ptrdiff_t>(k), v.end());
        return v[k];
    }
    double Max() const { return v.empty() ? 0 : *std::max_element(v.begin(), v.end()); }
    size_t Over(double x) const { return static_cast<size_t>(std::count_if(v.begin(), v.end(), [&](float a) { return a > x; })); }
};

// A vertex shader's outputs of all vertices and instances, from stream output.
class VsRunner {
public:
    static constexpr UINT kInstances = 3;
    VsRunner(TestDevice& d, Textures& tex) : dev_(d.dev.Get()), ctx_(d.ctx.Get()), tex_(tex), vertices_(d.dev.Get()) {
        const CD3D11_BUFFER_DESC so(kBytes, D3D11_BIND_STREAM_OUTPUT), st(kBytes, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
        dev_->CreateBuffer(&so, nullptr, &out_);
        dev_->CreateBuffer(&st, nullptr, &staging_);
    }
    // What a shader needs once: the objects and the layout of its outputs.
    struct Shader {
        Bytes code;
        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11GeometryShader> gs;
        UINT stride = 0, position = 0;
        std::vector<uint8_t> isFloat;  // per component
    };
    bool Make(const Bytes& code, const Signature& outputs, Shader& s) {
        s = {};
        s.code = code;
        std::vector<D3D11_SO_DECLARATION_ENTRY> decl;
        for (const auto& e : outputs) {
            const BYTE n = static_cast<BYTE>(e.mask & 8 ? 4 : e.mask & 4 ? 3 : e.mask & 2 ? 2 : 1);
            const BYTE first = static_cast<BYTE>(e.mask & 1 ? 0 : e.mask & 2 ? 1 : e.mask & 4 ? 2 : 3);
            if (s.stride + (n - first) * 4u > 512) break;  // 128 components at most
            if (e.systemValue == 1) s.position = s.stride;
            decl.push_back({0, e.name.c_str(), e.semanticIndex, 0, static_cast<BYTE>(n - first), 0});
            s.stride += (n - first) * 4u;
            s.isFloat.insert(s.isFloat.end(), static_cast<size_t>(n - first), e.componentType == 3);
        }
        return SUCCEEDED(dev_->CreateVertexShader(code.data(), code.size(), nullptr, &s.vs)) &&
               SUCCEEDED(dev_->CreateGeometryShaderWithStreamOutput(code.data(), code.size(), decl.data(),
                                                                    static_cast<UINT>(decl.size()), &s.stride, 1,
                                                                    D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &s.gs));
    }
    Bytes Run(const Shader& s, const Signature& inputs, const Bindings& b, const SceneBuffers& scene, int eye,
              ID3D11Buffer* rows, UINT views) {
        ctx_->ClearState();
        if (!vertices_.Bind(ctx_, s.code, inputs)) return {};
        ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
        ID3D11Buffer* cbs[14];
        scene.Get(eye, cbs);
        if (rows) cbs[kPatchSlot] = rows;
        ctx_->VSSetConstantBuffers(0, 14, cbs);
        const uint32_t own[kEyeViews] = {};
        tex_.Bind(b, false, own, 0);
        ctx_->VSSetShader(s.vs.Get(), nullptr, 0);
        ctx_->GSSetShader(s.gs.Get(), nullptr, 0);
        const UINT zero = 0, instances = kInstances * views;
        ctx_->SOSetTargets(1, out_.GetAddressOf(), &zero);
        ctx_->DrawInstanced(Vertices::kCount, instances, 0, 0);
        ctx_->SOSetTargets(0, nullptr, nullptr);
        ctx_->CopyResource(staging_.Get(), out_.Get());
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &m))) return {};
        const auto* p = static_cast<const uint8_t*>(m.pData);
        Bytes r(p, p + static_cast<size_t>(s.stride) * Vertices::kCount * instances);
        ctx_->Unmap(staging_.Get(), 0);
        return r;
    }

private:
    static constexpr UINT kBytes = Vertices::kCount * 512 * kInstances * kEyeViews;
    ID3D11Device* dev_;
    ID3D11DeviceContext* ctx_;
    Textures& tex_;
    Vertices vertices_;
    ComPtr<ID3D11Buffer> out_, staging_;
};

constexpr UINT kScreenW = 2414, kScreenH = 2024;  // outer at the size of a headset

// The distance on the screen, or -1 for a point behind the eye or far outside.
double PixelError(const float want[4], const float got[4]) {
    if (!memcmp(want, got, 16)) return 0;
    if (!(want[3] > 0.05f) || std::fabs(want[0]) > 1.5f * want[3] || std::fabs(want[1]) > 1.5f * want[3]) return -1;
    const double dx = (static_cast<double>(got[0]) / got[3] - static_cast<double>(want[0]) / want[3]) * 0.5 * kScreenW;
    const double dy = (static_cast<double>(got[1]) / got[3] - static_cast<double>(want[1]) / want[3]) * 0.5 * kScreenH;
    const double d = std::sqrt(dx * dx + dy * dy);
    return std::isfinite(d) ? d : 1e9;
}

std::vector<std::filesystem::path> ShaderFiles(const std::string& dir, const char* kind, int part, int parts) {
    std::vector<std::filesystem::path> files, mine;
    for (const auto& e : std::filesystem::directory_iterator(dir))
        if (e.path().extension() == ".dxbc" && e.path().filename().string().rfind(kind, 0) == 0) files.push_back(e.path());
    std::sort(files.begin(), files.end());
    for (size_t i = 0; i < files.size(); ++i)
        if (static_cast<int>(i % static_cast<size_t>(parts)) == part) mine.push_back(files[i]);
    return mine;
}

// The limits of the right eye's error: pixels, and the part of an output's size (at least 1).
constexpr double kMaxPixels = 0.01, kMaxOutput = 1e-3;
// Where the bits must be equal: some drivers round a constant's product another way once it comes through a temp.
constexpr double kRounding = 1e-5;

// The largest difference of two images of float targets, as a part of the value (at least 1); 0: the same bits.
double Difference(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
    if (a.size() != b.size()) return 1e9;
    double worst = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i] == b[i]) continue;
        float x, y;
        memcpy(&x, &a[i], 4);
        memcpy(&y, &b[i], 4);
        if (std::isnan(x) && std::isnan(y)) continue;
        const double d = std::fabs(static_cast<double>(x) - y) / std::max(1.0f, std::fabs(y));
        worst = std::max(worst, std::isfinite(d) ? std::max(d, 1e-12) : 1e9);
    }
    return worst;
}

// --- pixel shaders ---

constexpr UINT kPsSize = 64, kPsPrims = 64, kPsRows = 64, kPsCorner = 32, kFocusSize[2] = {48, 40};

// A vertex shader whose outputs are the inputs of a pixel shader, from a buffer: 64 rows for each instance (a quad), the
// outputs by register and from row 32 the four corners.
Bytes InputVs(const Signature& inputs) {
    using namespace tokens;
    constexpr uint32_t kOutput = 2, kIadd = 0x1E, kRet = 0x3E, kDclInputSgv = 0x60;
    Signature in, out;
    auto element = [](const char* name, uint32_t sv, uint32_t type, uint32_t reg, uint8_t mask, uint8_t rw) {
        SigElement e;
        e.name = name;
        e.systemValue = sv;
        e.componentType = type;
        e.reg = reg;
        e.mask = mask;
        e.rwMask = rw;
        return e;
    };
    in.push_back(element("SV_VertexID", 6, 1, 0, 1, 1));
    in.push_back(element("SV_InstanceID", 8, 1, 1, 1, 1));
    std::vector<uint32_t> t = {0x00010050, 0,
                               kOpDclConstantBuffer | kDynamicIndexed | (4u << 24), kSrcCbXyzw, 0, kPsPrims * kPsRows,
                               kDclInputSgv | (4u << 24), Dst(kOperandInput, 1), 0, 6,
                               kDclInputSgv | (4u << 24), Dst(kOperandInput, 1), 1, 8};
    std::vector<uint32_t> body;
    uint32_t used = 0;
    bool position = false;
    auto output = [&](SigElement e) {
        const uint32_t mask = e.mask;
        e.rwMask = static_cast<uint8_t>(0xF & ~mask);
        out.push_back(e);
        used |= 1u << e.reg;
        if (e.systemValue)
            t.insert(t.end(), {kOpDclOutputSiv | (4u << 24), Dst(kOutput, mask), e.reg, e.systemValue});
        else
            t.insert(t.end(), {kOpDclOutput | (3u << 24), Dst(kOutput, mask), e.reg});
        const bool pos = e.systemValue == 1;
        body.insert(body.end(), {kOpMov | (8u << 24), Dst(kOutput, mask), e.reg, kSrcCbRelXyzw, 0, pos ? kPsCorner : e.reg,
                                 Select1(kOperandTemp, pos ? 1 : 0), 0});
    };
    for (const auto& e : inputs) {
        if (e.systemValue == 7 || e.systemValue == 9 || e.systemValue == 10) continue;  // made after the vertex shader
        position = position || e.systemValue == 1;
        output(e);
    }
    if (!position) {
        uint32_t reg = 0;
        while (used & (1u << reg)) ++reg;
        output(element("SV_Position", 1, 3, reg, 0xF, 0));
    }
    output(element(kViewSemantic, 0, 1, kViewReg, 1, 0));
    t.insert(t.end(), {kOpDclTemps | (2u << 24), 1,
                       kOpIshl | (7u << 24), Dst(kOperandTemp, 1), 0, Select1(kOperandInput, 0), 1, kSrcImm1, 6,
                       kIadd | (7u << 24), Dst(kOperandTemp, 2), 0, Select1(kOperandTemp, 0), 0, Select1(kOperandInput, 0), 0});
    t.insert(t.end(), body.begin(), body.end());
    t.push_back(kRet | (1u << 24));
    t[1] = static_cast<uint32_t>(t.size());
    std::vector<Chunk> chunks = {WriteSignature(FourCC('I', 'S', 'G', 'N'), in), WriteSignature(FourCC('O', 'S', 'G', 'N'), out), {}};
    chunks[2].fourcc = FourCC('S', 'H', 'E', 'X');
    chunks[2].data.resize(t.size() * 4);
    memcpy(chunks[2].data.data(), t.data(), chunks[2].data.size());
    return Build(chunks);
}

// The targets a pixel shader writes, `slices` of each; the last view of each covers all slices.
struct Targets {
    std::vector<ComPtr<ID3D11Texture2D>> tex, staging;
    std::vector<uint32_t> slot;
    std::vector<uint8_t> isFloat;
    std::vector<std::vector<ComPtr<ID3D11RenderTargetView>>> rtv;  // [target][slice]
    ComPtr<ID3D11Texture2D> depth;
    ComPtr<ID3D11DepthStencilView> dsv;
    UINT size = 0, slices = 0;

    bool Make(ID3D11Device* dev, const Signature& outputs, UINT n, UINT count, bool withDepth) {
        *this = {};
        size = n, slices = count;
        for (const auto& e : outputs) {
            if (_stricmp(e.name.c_str(), "SV_Target") || e.semanticIndex >= 8) continue;
            const DXGI_FORMAT f = e.componentType == 1   ? DXGI_FORMAT_R32G32B32A32_UINT
                                  : e.componentType == 2 ? DXGI_FORMAT_R32G32B32A32_SINT
                                                         : DXGI_FORMAT_R32G32B32A32_FLOAT;
            const CD3D11_TEXTURE2D_DESC d(f, n, n, count, 1, D3D11_BIND_RENDER_TARGET);
            const CD3D11_TEXTURE2D_DESC s(f, n, n, count, 1, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
            tex.emplace_back(), staging.emplace_back(), rtv.emplace_back();
            slot.push_back(e.semanticIndex);
            isFloat.push_back(e.componentType == 3);
            if (FAILED(dev->CreateTexture2D(&d, nullptr, &tex.back())) || FAILED(dev->CreateTexture2D(&s, nullptr, &staging.back())))
                return false;
            for (UINT i = 0; i <= count; ++i) {
                const CD3D11_RENDER_TARGET_VIEW_DESC r(D3D11_RTV_DIMENSION_TEXTURE2DARRAY, f, 0, i < count ? i : 0, i < count ? 1 : count);
                rtv.back().emplace_back();
                if (FAILED(dev->CreateRenderTargetView(tex.back().Get(), &r, &rtv.back().back()))) return false;
            }
        }
        if (!withDepth) return true;
        const CD3D11_TEXTURE2D_DESC z(DXGI_FORMAT_D32_FLOAT, n, n, count, 1, D3D11_BIND_DEPTH_STENCIL);
        const CD3D11_DEPTH_STENCIL_VIEW_DESC zv(D3D11_DSV_DIMENSION_TEXTURE2DARRAY, DXGI_FORMAT_D32_FLOAT, 0, 0, count);
        return SUCCEEDED(dev->CreateTexture2D(&z, nullptr, &depth)) && SUCCEEDED(dev->CreateDepthStencilView(depth.Get(), &zv, &dsv));
    }
    void Clear(ID3D11DeviceContext* ctx) {
        const float c[4] = {-7, -7, -7, -7};
        for (auto& t : rtv) ctx->ClearRenderTargetView(t[slices].Get(), c);
        if (dsv) ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1, 0);
    }
    void Bind(ID3D11DeviceContext* ctx, UINT slice) {
        ID3D11RenderTargetView* v[8] = {};
        for (size_t i = 0; i < rtv.size(); ++i) v[slot[i]] = rtv[i][slice].Get();
        ctx->OMSetRenderTargets(8, v, dsv.Get());
    }
    // [slice]: all targets after each other, 4 values a pixel.
    std::vector<std::vector<uint32_t>> Read(ID3D11DeviceContext* ctx) {
        std::vector<std::vector<uint32_t>> r(slices);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        for (size_t i = 0; i < tex.size(); ++i) ctx->CopyResource(staging[i].Get(), tex[i].Get());
        for (size_t i = 0; i < tex.size(); ++i)
            for (UINT s = 0; s < slices; ++s) {
                D3D11_MAPPED_SUBRESOURCE m;
                if (FAILED(ctx->Map(staging[i].Get(), s, D3D11_MAP_READ, 0, &m))) return {};
                const size_t at = r[s].size();
                r[s].resize(at + static_cast<size_t>(size) * size * 4);
                for (UINT y = 0; y < size; ++y)
                    memcpy(&r[s][at + static_cast<size_t>(y) * size * 4], static_cast<const char*>(m.pData) + y * m.RowPitch, size * 16u);
                ctx->Unmap(staging[i].Get(), s);
            }
        return r;
    }
};

ComPtr<ID3D11RasterizerState> NoCull(ID3D11Device* dev) {
    CD3D11_RASTERIZER_DESC rd{CD3D11_DEFAULT()};
    rd.CullMode = D3D11_CULL_NONE;
    ComPtr<ID3D11RasterizerState> r;
    dev->CreateRasterizerState(&rd, &r);
    return r;
}

struct Card {
    TestDevice d;
    Textures tex;
    bool Open(UINT vendor) {
        return OpenTestDevice(d, vendor, false, true) && d.anyShaderSlice && tex.Make(d.dev.Get(), d.ctx.Get());
    }
};

std::string Name(const std::filesystem::path& p) { return p.stem().string(); }

}  // namespace

int RunEyesVsDir(const std::string& dir, int part, int parts, unsigned onlyVendor, bool verbose) {
    const auto files = ShaderFiles(dir, "vs", part, parts);
    bool ok = !files.empty();
    int cards = 0;
    for (const UINT vendor : {kVendorNvidia, kVendorAmd}) {
        if (onlyVendor && vendor != onlyVendor) continue;
        Card card;
        if (!card.Open(vendor)) continue;
        ++cards;
        ID3D11Device* dev = card.d.dev.Get();
        VsRunner run(card.d, card.tex);
        const MvrVsPatchOptions opt = EyesVsOptions();
        std::vector<std::unique_ptr<EyeScene>> scenes;
        std::vector<std::unique_ptr<SceneBuffers>> buffers;
        std::vector<ComPtr<ID3D11Buffer>> on, off;
        for (const Placement& p : kPlacements) {
            scenes.push_back(std::make_unique<EyeScene>(p, kScreenW, kScreenH, 77 + static_cast<uint32_t>(scenes.size())));
            if (!scenes.back()->made) return Out("MakeEyeMatrices failed\n"), 1;
            buffers.push_back(std::make_unique<SceneBuffers>(dev, *scenes.back()));
            on.push_back(MakeRows(dev, scenes.back()->VsRows(opt, true)));
            off.push_back(MakeRows(dev, scenes.back()->VsRows(opt, false)));
        }
        const size_t n = scenes.size();
        int tried = 0, passed = 0, notRun = 0, keyOff = 0, left = 0, focusLeft = 0, right = 0, eyeFree = 0;
        std::map<std::string, int> refused;
        std::vector<Errors> pixels(n), attributes(n), focusError(n);
        // By the bits of the original's position in both eyes: the bits of the patch's in the right eye.
        std::map<Bytes, std::map<Bytes, std::vector<std::string>>> samePosition;
        for (const auto& f : files) {
            const Bytes code = ReadFile(f);
            Bytes patched;
            MvrVsPatchInfo info;
            std::string err;
            ++tried;
            if (!PatchVsForMvr(code.data(), code.size(), opt, patched, &info, &err)) {
                ++refused[err];
                if (verbose) Out("  %s: refused, %s\n", Name(f).c_str(), err.c_str());
                continue;
            }
            const auto inputs = ReadSig(code, "ISGN"), outputs = ReadSig(code, "OSGN");
            const Bindings binds(code);
            VsRunner::Shader a, b;
            if (!run.Make(code, outputs, a) || !run.Make(patched, outputs, b)) {
                ++notRun;
                Out("  %s: not created\n", Name(f).c_str());
                continue;
            }
            bool sameOff = true, sameLeft = true, sameFocus = true, inLimit = true, ran = true;
            Bytes positions, rightPositions;
            const size_t stride = a.stride, at = a.position, instance = stride * Vertices::kCount;
            for (size_t s = 0; s < n && ran; ++s) {
                const Bytes refL = run.Run(a, inputs, binds, *buffers[s], 0, nullptr, 1),
                            refR = run.Run(a, inputs, binds, *buffers[s], 1, nullptr, 1),
                            plain = run.Run(b, inputs, binds, *buffers[s], 0, off[s].Get(), 1),
                            got = run.Run(b, inputs, binds, *buffers[s], 0, on[s].Get(), kEyeViews);
                ran = !refL.empty() && refR.size() == refL.size() && got.size() == kEyeViews * refL.size();
                if (!ran) break;
                sameOff = sameOff && plain == refL;
                for (UINT i = 0; i < VsRunner::kInstances; ++i)
                    for (UINT v = 0; v < Vertices::kCount; ++v) {
                        const size_t k = i * instance + v * stride;
                        const uint8_t* view[kEyeViews];
                        for (uint32_t w = 0; w < kEyeViews; ++w) view[w] = &got[(i * kEyeViews + w) * instance + v * stride];
                        const uint8_t *l = &refL[k], *r = &refR[k];
                        sameLeft = sameLeft && !memcmp(l, view[kOuterL], stride);
                        for (int e = 0; e < 2; ++e) {  // focus: outer's outputs, the position times the matrix
                            const uint8_t *o = view[e], *z = view[2 + e];
                            sameFocus = sameFocus && !memcmp(o, z, at) && !memcmp(o + at + 16, z + at + 16, stride - at - 16);
                            float p[4], q[4];
                            memcpy(p, o + at, 16);
                            memcpy(q, z + at, 16);
                            for (int c = 0; c < 4; ++c) {
                                double want = 0, size = 1e-30;
                                for (int j = 0; j < 4; ++j) {
                                    want += static_cast<double>(scenes[s]->focus[e][c][j]) * p[j];
                                    size += std::fabs(static_cast<double>(scenes[s]->focus[e][c][j]) * p[j]);
                                }
                                if (std::isfinite(want)) focusError[s].Add(std::fabs(q[c] - want) / size);
                            }
                        }
                        float want[4], have[4];
                        memcpy(want, r + at, 16);
                        memcpy(have, view[kOuterR] + at, 16);
                        const double px = PixelError(want, have);
                        if (px >= 0) pixels[s].Add(px);
                        inLimit = inLimit && px <= kMaxPixels;
                        if (verbose && px > kMaxPixels) Out("  %s: %s, %.4f px\n", Name(f).c_str(), kPlacements[s].name, px);
                        for (size_t c = 0; c < stride / 4; ++c) {
                            if (c * 4 >= at && c * 4 < at + 16) continue;
                            float x, y;
                            memcpy(&x, r + c * 4, 4);
                            memcpy(&y, view[kOuterR] + c * 4, 4);
                            if (!memcmp(&x, &y, 4) || (std::isnan(x) && std::isnan(y))) continue;
                            const double d = a.isFloat[c] ? std::fabs(static_cast<double>(x) - y) / std::max(1.0f, std::fabs(x)) : 1;
                            attributes[s].Add(std::isfinite(d) ? d : 1e9);
                            inLimit = inLimit && d <= kMaxOutput;
                            if (verbose && !(d <= kMaxOutput))
                                Out("  %s: %s, output component %zu: %g for %g\n", Name(f).c_str(), kPlacements[s].name, c, y, x);
                        }
                        positions.insert(positions.end(), l + at, l + at + 16);
                        positions.insert(positions.end(), r + at, r + at + 16);
                        rightPositions.insert(rightPositions.end(), view[kOuterR] + at, view[kOuterR] + at + 16);
                    }
            }
            if (!ran) {
                ++notRun;
                continue;
            }
            samePosition[positions][rightPositions].push_back(Name(f));
            keyOff += sameOff, left += sameLeft, focusLeft += sameFocus, right += inLimit;
            eyeFree += info.eyeConstants == 0;
            passed += sameOff && sameLeft && sameFocus && inLimit;
        }
        size_t groups = 0, split = 0;
        for (const auto& [k, g] : samePosition) {
            size_t shaders = 0;
            for (const auto& [bits, names] : g) shaders += names.size();
            groups += shaders > 1;
            split += g.size() > 1;
        }
        int refusedCount = 0;
        for (const auto& [why, c] : refused) refusedCount += c;
        Out("  vertex shaders %d: passed %d, refused %d, not run %d (%d of the passed read no constant of the eye)\n", tried, passed,
            refusedCount, notRun, eyeFree);
        for (const auto& [why, c] : refused) Out("    refused %d: %s\n", c, why.c_str());
        Out("  bit by bit: key off %d, outer L %d, focus as outer but for the position %d; right eye within %.2g px and %.1g of "
            "each output: %d\n", keyOff, left, focusLeft, kMaxPixels, kMaxOutput, right);
        for (size_t s = 0; s < n; ++s)
            Out("    %-24s outer R position up to %.5f px (99.9%%: %.5f), other outputs up to %.2g (99.9%%: %.2g); focus position "
                "against the matrix %.2g\n", kPlacements[s].name, pixels[s].Max(), pixels[s].Quantile(0.999), attributes[s].Max(),
                attributes[s].Quantile(0.999), focusError[s].Max());
        Out("  shaders with one position in both eyes: %zu groups, %zu with another right eye position in one of them\n", groups, split);
        if (verbose)
            for (const auto& [k, g] : samePosition)
                if (g.size() > 1)
                    for (const auto& [bits, names] : g) Out("    %zu like %s\n", names.size(), names[0].c_str());
        ok = ok && passed + refusedCount == tried && split == 0;
    }
    return ok && cards ? 0 : 1;
}

namespace {

struct PsCase {
    std::string name;
    Bytes code, reference;  // empty reference: the original, with the view's own inputs
};

int RunPsCases(const std::vector<PsCase>& cases, unsigned onlyVendor, bool verbose) {
    bool ok = !cases.empty();
    int cards = 0;
    for (const UINT vendor : {kVendorNvidia, kVendorAmd}) {
        if (onlyVendor && vendor != onlyVendor) continue;
        Card card;
        if (!card.Open(vendor)) continue;
        ++cards;
        ID3D11Device* dev = card.d.dev.Get();
        ID3D11DeviceContext* ctx = card.d.ctx.Get();
        EyeScene scene(kPlacements[1], kPsSize, kPsSize, 99);
        // The size of the screen in every view, and for focus a part of the screen: powers of two, so both ways are exact.
        ViewRows views[kEyeViews] = {{kPsSize, kPsSize}, {kPsSize, kPsSize}, {kFocusSize[0], kFocusSize[0]}, {kFocusSize[1], kFocusSize[1]}};
        const float so[2][4] = {{0.5f, 0.25f, 0.25f, 0.5f}, {0.25f, 0.5f, 0.5f, 0.125f}};
        memcpy(views[kFocusL].so, so[0], 16);
        memcpy(views[kFocusR].so, so[1], 16);
        const bool scaled = ok && !cases[0].reference.empty();
        for (uint32_t v = 1; v < kEyeViews && scaled; ++v)
            for (int c = 0; c < 2; ++c) views[v].scale[c] = 1.0f - 0.125f * static_cast<float>(v + c);
        ComPtr<ID3D11Buffer> referenceRows[kEyeViews];
        for (uint32_t v = 0; v < kEyeViews; ++v) referenceRows[v] = MakeBuffer(dev, sizeof(ViewRows), D3D11_BIND_CONSTANT_BUFFER, &views[v]);
        const auto rowsOn = MakeRows(dev, PsRows(scene, views, true)), rowsOff = MakeRows(dev, PsRows(scene, views, false));
        SceneBuffers buffers(dev, scene);
        ComPtr<ID3D11Buffer> camera[kEyeViews];
        for (uint32_t v = 0; v < kEyeViews; ++v) {
            std::vector<float> c = scene.slots[EyeOfView(v)][kCameraSlot];
            memcpy(&c[116], views[v].viewport, 16);
            memcpy(&c[96 + 2], views[v].screen + 2, 8);
            c[96] = c[97] = 1;  // the scale of the screen UV, as in the game
            camera[v] = MakeBuffer(dev, kCbBytes, D3D11_BIND_CONSTANT_BUFFER, c.data());
        }
        const auto raster = NoCull(dev);
        const CD3D11_BUFFER_DESC ad(kPsPrims * kPsRows * 16, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
        ComPtr<ID3D11Buffer> attributes;
        dev->CreateBuffer(&ad, nullptr, &attributes);
        std::map<std::string, std::pair<ComPtr<ID3D11VertexShader>, int>> vertexShaders;
        std::map<std::string, int> refused;
        std::map<std::string, Targets> targets;
        int tried = 0, passed = 0, asIs = 0, notRun = 0, wrong = 0, eyeRead = 0, blank = 0, rounded = 0;
        double worst = 0;
        for (const PsCase& f : cases) {
            const Bytes& code = f.code;
            const auto inputs = ReadSig(code, "ISGN"), outputs = ReadSig(code, "OSGN");
            Bytes patched;
            MvrPsPatchInfo info;
            std::string err;
            ++tried;
            const auto r = PatchPsForMvr(code.data(), code.size(), EyesPsOptions(), patched, &info, &err);
            if (r == MvrPsPatchResult::Refused) {
                ++refused[err];
                if (verbose) Out("  %s: refused, %s\n", f.name.c_str(), err.c_str());
                continue;
            }
            const bool made = r == MvrPsPatchResult::Patched;
            eyeRead += made && info.eyeConstants;
            ComPtr<ID3D11PixelShader> original, ps;
            const Bytes& reference = scaled ? f.reference : code;
            const HRESULT hr = dev->CreatePixelShader(reference.data(), reference.size(), nullptr, &original);
            const HRESULT hr2 = made ? dev->CreatePixelShader(patched.data(), patched.size(), nullptr, &ps) : S_OK;
            if (FAILED(hr) || FAILED(hr2)) {
                ++notRun;
                Out("  %s: CreatePixelShader 0x%08lX, patched 0x%08lX\n", f.name.c_str(), static_cast<unsigned long>(hr), static_cast<unsigned long>(hr2));
                continue;
            }
            if (!made) ps = original;
            const Bytes vsCode = InputVs(inputs);
            auto& vs = vertexShaders[std::string(vsCode.begin(), vsCode.end())];
            if (!vs.first && FAILED(dev->CreateVertexShader(vsCode.data(), vsCode.size(), nullptr, &vs.first))) {
                ++notRun;
                Out("  %s: no vertex shader for its inputs\n", f.name.c_str());
                continue;
            }
            std::string kind;
            for (const auto& e : outputs) kind += e.name + std::to_string(e.semanticIndex) + char('0' + e.componentType);
            Targets& t = targets[kind];
            if (!t.size && !t.Make(dev, outputs, kPsSize, 1, false)) {
                ++notRun;
                continue;
            }
            const Bindings binds(code);
            // One value of each input for a primitive, so interpolation and derivatives are the same everywhere.
            Random rnd{static_cast<uint32_t>(tried) * 31 + 5};
            std::vector<float> base(kPsPrims * kPsRows * 4);
            for (UINT p = 0; p < kPsPrims; ++p) {
                float* rows = &base[static_cast<size_t>(p) * kPsRows * 4];
                for (UINT i = 0; i < kPsCorner * 4; ++i) rows[i] = rnd() * 2 - 1;
                for (const auto& e : inputs) {
                    if (e.componentType == 1 || e.componentType == 2)
                        for (UINT c = 0; c < 4; ++c) {
                            const uint32_t u = static_cast<uint32_t>(rnd() * 4);
                            if (e.mask & (1u << c)) memcpy(&rows[e.reg * 4 + c], &u, 4);
                        }
                }
                for (UINT i = 0; i < kPsCorner; ++i) {
                    if (!(info.screenInputMask & (1u << i))) continue;
                    rows[i * 4] = static_cast<float>(static_cast<int>(rnd() * 64)) / 64;
                    rows[i * 4 + 1] = static_cast<float>(static_cast<int>(rnd() * 64)) / 64;
                    rows[i * 4 + 3] = p % 2 ? 1.0f : 2.0f;
                }
                for (const auto& u : info.dividedInputs)
                    for (const uint32_t c : {u.x, u.y})
                        if (c < 4) rows[u.reg * 4 + c] = static_cast<float>(static_cast<int>(rnd() * 64)) / 64;
                for (UINT c = 0; c < 4; ++c) {
                    const float x = static_cast<float>(p % 8 + (c & 1)) / 4 - 1, y = 1 - static_cast<float>(p / 8 + (c >> 1)) / 4;
                    const float pos[4] = {x, y, 0.5f, 1};
                    memcpy(&rows[(kPsCorner + c) * 4], pos, 16);
                }
            }
            auto draw = [&](ID3D11PixelShader* shader, uint32_t view, bool patch, bool on) {
                std::vector<float> a = base;
                for (UINT p = 0; p < kPsPrims; ++p) {
                    float* rows = &a[static_cast<size_t>(p) * kPsRows * 4];
                    memcpy(&rows[kViewReg * 4], &view, 4);
                    for (UINT i = 0; i < kPsCorner && !patch; ++i) {
                        if (!(info.screenInputMask & (1u << i))) continue;
                        const float w = rows[i * 4 + 3], *k = views[view].so;
                        rows[i * 4] = rows[i * 4] * k[0] + w * k[2];
                        rows[i * 4 + 1] = rows[i * 4 + 1] * k[1] + w * k[3];
                    }
                    // A UV that the vertex shader has divided: the view's own, too.
                    std::set<uint32_t> done;
                    for (const auto& u : info.dividedInputs) {
                        const float* k = views[view].so;
                        if (patch || !done.insert(u.reg * 16 + u.x * 4 + u.y).second) continue;
                        if (u.x < 4) rows[u.reg * 4 + u.x] = rows[u.reg * 4 + u.x] * k[0] + k[2];
                        if (u.y < 4) rows[u.reg * 4 + u.y] = rows[u.reg * 4 + u.y] * k[1] + k[3];
                    }
                }
                D3D11_MAPPED_SUBRESOURCE m;
                if (FAILED(ctx->Map(attributes.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return std::vector<uint32_t>();
                memcpy(m.pData, a.data(), a.size() * 4);
                ctx->Unmap(attributes.Get(), 0);
                const uint32_t own[kEyeViews] = {view}, all[kEyeViews] = {0, 1, 2, 3};
                for (const auto& x : binds.textures)
                    for (uint32_t v = 0; v < kEyeViews; ++v) card.tex.Get(x, x.screen >= 0 ? 100 + 10 * v + x.screen : x.reg);
                ctx->ClearState();
                const CD3D11_VIEWPORT vp(0.0f, 0.0f, static_cast<float>(kPsSize), static_cast<float>(kPsSize));
                ctx->RSSetViewports(1, &vp);
                ctx->RSSetState(raster.Get());
                ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                ctx->VSSetShader(vs.first.Get(), nullptr, 0);
                ctx->VSSetConstantBuffers(0, 1, attributes.GetAddressOf());
                ID3D11Buffer* cbs[14];
                buffers.Get(patch ? 0 : static_cast<int>(EyeOfView(view)), cbs);
                cbs[kCameraSlot] = patch ? camera[0].Get() : camera[view].Get();
                if (patch)
                    cbs[kPatchSlot] = on ? rowsOn.Get() : rowsOff.Get();
                else if (scaled)
                    cbs[kPatchSlot] = referenceRows[view].Get();
                ctx->PSSetConstantBuffers(0, 14, cbs);
                card.tex.Bind(binds, true, patch ? all : own, patch ? kEyeViews - 1 : 0);
                ctx->PSSetShader(shader, nullptr, 0);
                t.Clear(ctx);
                t.Bind(ctx, 0);
                ctx->DrawInstanced(4, kPsPrims, 0, 0);
                auto px = t.Read(ctx);
                return px.empty() ? std::vector<uint32_t>() : px[0];
            };
            bool drawn = false;
            double apart = 0;
            for (uint32_t v = 0; v < kEyeViews; ++v) {
                const auto want = draw(original.Get(), v, false, false), got = draw(ps.Get(), v, true, true);
                const double d = Difference(got, want);
                apart = std::max(apart, d);
                if (verbose && d > 0) Out("  %s: view %u up to %.2g apart\n", f.name.c_str(), v, d);
                const float clear = -7;
                uint32_t bits;
                memcpy(&bits, &clear, 4);
                for (size_t i = 0; i < want.size() && !drawn; ++i) drawn = want[i] != bits;
            }
            apart = std::max(apart, Difference(draw(ps.Get(), kFocusR, true, false), draw(original.Get(), 0, false, false)));  // key off
            blank += !drawn && !t.tex.empty();
            if (apart > kRounding) {
                ++wrong;
                Out("  %s: %s, a view is %.2g apart\n", f.name.c_str(), made ? "patched" : "said to need no patch", apart);
            } else {
                ++(made ? passed : asIs);
                rounded += apart > 0;
                worst = std::max(worst, apart);
            }
            if (dev->GetDeviceRemovedReason() != S_OK) return Out("  device removed at %s\n", f.name.c_str()), 1;
        }
        int refusedCount = 0;
        for (const auto& [why, c] : refused) refusedCount += c;
        Out("  pixel shaders %d: patched and equal in all four views %d (%d of the patched read a constant of the eye), right as "
            "they are %d, refused %d, wrong %d, not run %d; %d drew nothing with these inputs\n", tried, passed, eyeRead, asIs, refusedCount, wrong, notRun, blank);
        if (rounded) Out("    %d of them equal but for the rounding, up to %.2g\n", rounded, worst);
        for (const auto& [why, c] : refused) Out("    refused %d: %s\n", c, why.c_str());
        ok = ok && !wrong && !notRun;
    }
    return ok && cards ? 0 : 1;
}

}  // namespace

int RunEyesPsDir(const std::string& dir, int part, int parts, unsigned vendor, bool verbose) {
    std::vector<PsCase> cases;
    for (const auto& f : ShaderFiles(dir, "ps", part, parts)) cases.push_back({Name(f), ReadFile(f), {}});
    return RunPsCases(cases, vendor, verbose);
}

// The shaders of an instance per eye with Multi-View Rendering (MvrVsPatchOptions::pairs), patched and made on the NVIDIA card:
// every shader that the four instances take must have one.
int RunPairsMake(const std::string& dir, bool verbose) {
    Card card;
    if (!card.Open(kVendorNvidia) || NvAPI_Initialize() != NVAPI_OK) return Out("No NVIDIA card\n"), 1;
    ID3D11Device* dev = card.d.dev.Get();
    bool ok = true;
    for (const int kind : {0, 1, 2}) {
        const bool pixel = kind == 2, corner = kind == 1;
        int tried = 0, both = 0, fourOnly = 0, made = 0;
        std::map<std::string, int> why;
        for (const auto& f : ShaderFiles(dir, pixel ? "ps" : "vs", 0, 1)) {
            const Bytes code = ReadFile(f);
            Bytes four, pair;
            std::string err;
            MvrVsPatchOptions v = EyesVsOptions();
            MvrPsPatchOptions p = EyesPsOptions();
            const auto patch = [&](Bytes& out) {
                return pixel ? PatchPsForMvr(code.data(), code.size(), p, out, nullptr, &err) == MvrPsPatchResult::Patched
                             : PatchVsForMvr(code.data(), code.size(), v, out, nullptr, &err);
            };
            ++tried;
            if (!patch(four)) continue;
            v.pairs = p.pairs = true;
            p.viewInput = false;
            v.view0 = corner;
            if (!patch(pair)) {
                ++fourOnly;
                ++why[err];
                if (verbose) Out("  %s: %s\n", Name(f).c_str(), err.c_str());
                continue;
            }
            ++both;
            if (pixel) {
                ComPtr<ID3D11PixelShader> ps;
                made += SUCCEEDED(dev->CreatePixelShader(pair.data(), pair.size(), nullptr, &ps));
                continue;
            }
            NV_CUSTOM_SEMANTIC sem[2] = {};
            for (auto& s : sem) s.version = NV_CUSTOM_SEMANTIC_VERSION;
            sem[0].NVCustomSemanticType = NV_POSITION_SEMANTIC;
            strcpy_s(sem[0].NVCustomSemanticNameString, "NV_POSITION");
            sem[1].NVCustomSemanticType = NV_CLIP_DISTANCE_0_SEMANTIC;
            strcpy_s(sem[1].NVCustomSemanticNameString, "NV_CLIP_DISTANCE_0");
            NvAPI_D3D11_CREATE_VERTEX_SHADER_EX args = {};
            args.version = NVAPI_D3D11_CREATEVERTEXSHADEREX_VERSION;
            args.NumCustomSemantics = 2;
            args.pCustomSemantics = sem;
            ComPtr<ID3D11VertexShader> vs;
            const NvAPI_Status st = NvAPI_D3D11_CreateVertexShaderEx(dev, pair.data(), pair.size(), nullptr, &args, &vs);
            made += st == NVAPI_OK && vs;
            if (st != NVAPI_OK) ++why["NvAPI_D3D11_CreateVertexShaderEx " + std::to_string(st)];
        }
        Out("  %s shaders %d: patched both ways %d (made %d), for four instances only %d\n", pixel ? "pixel" : corner ? "vertex (corner layout)" : "vertex", tried, both, made, fourOnly);
        for (const auto& [text, n] : why) Out("    %d: %s\n", n, text.c_str());
        ok = ok && both && made == both;
    }
    return ok ? 0 : 1;
}

int RunEyesCase() {
    Out("[the pixel shader patch for four views]\n");
    const std::string source = R"(
cbuffer COMMON_BUFFER2 : register(b12) {
  row_major float4x4 view; row_major float4x4 viewI; row_major float4x4 projMatrix; row_major float4x4 viewProj;
  row_major float4x4 viewProjI; row_major float4x4 globalMatrix0;
  float4 screenSpaceDimensions; float4 rest0[4]; float4 viewportPixelDimensions; float4 rest1[16]; float3 worldCameraPos;
};
#ifdef REFERENCE
cbuffer Rows : register(b3) { float4 so; float4 scale; };
#define SCALE scale.xy
#else
#define SCALE 1
#endif
Texture2D globalTexture2 : register(t4); Texture2D globalTexture3 : register(t1); Texture2D diffuseMap : register(t0);
SamplerState smp : register(s0);
float4 main(float4 screen : TEXCOORD0, float4 normal : TEXCOORD1, float4 pos : SV_Position) : SV_Target {
  float2 uv = screen.xy / screen.w;
  int2 texel = clamp(floor(uv * viewportPixelDimensions.zw), 0, viewportPixelDimensions.xy - 1);
  float4 a = globalTexture2.Load(int3(texel, 0)), b = globalTexture3.SampleLevel(smp, uv * SCALE, 0);
  float4 c = globalTexture2.Gather(smp, (uv + screenSpaceDimensions.zw) * SCALE);
  float3 n = mul(normal.xyz, (float3x3)viewI) + worldCameraPos;
  return a + b * 2 + c * 4 + diffuseMap.SampleLevel(smp, normal.xy, 0) + float4(n, projMatrix[2].x);
}
)";
    PsCase c;
    c.name = "own shader";
    for (int k = 0; k < 2; ++k) {
        ComPtr<ID3DBlob> code, err;
        const D3D_SHADER_MACRO defines[] = {{k ? "REFERENCE" : "PATCHED", "1"}, {nullptr, nullptr}};
        if (FAILED(D3DCompile(source.data(), source.size(), nullptr, defines, nullptr, "main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                              &code, &err)))
            return Out("  compile failed: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?"), 1;
        const auto* p = static_cast<const uint8_t*>(code->GetBufferPointer());
        (k ? c.reference : c.code).assign(p, p + code->GetBufferSize());
    }
    const int failed = RunPsCases({c}, 0, true);
    Out("  -> %s\n", failed ? "FAIL" : "PASS");
    return failed;
}

namespace {

// One pass with four views against today's two passes with two.
class PairRunner {
public:
    static constexpr UINT kSize = 256;
    PairRunner(Card& c, EyeScene& scene)
        : dev_(c.d.dev.Get()), ctx_(c.d.ctx.Get()), tex_(c.tex), vertices_(c.d.dev.Get()), buffers_(c.d.dev.Get(), scene), scene_(scene),
          views_{{kSize, kSize}, {kSize, kSize}, {kSize, kSize}, {kSize, kSize}} {
        // Focus of an eye as a part of outer's image: u' = 2.5 u + ..., from the focus matrix.
        for (int e = 0; e < 2; ++e) {
            const float ox = scene.focus[e][0][3], oy = scene.focus[e][1][3];
            const float so[4] = {2.5f, 2.5f, 0.5f * (1 + ox - 2.5f), 0.5f * (1 - oy - 2.5f)};
            memcpy(views_[2 + e].so, so, 16);
        }
        vsRows_ = MakeRows(dev_, scene.VsRows(EyesVsOptions(), true));
        psRows_ = MakeRows(dev_, PsRows(scene, views_, true));
        for (uint32_t e = 0; e < 2; ++e) {
            float v[20] = {}, p[kMvrPsRows * 4] = {};
            memcpy(v, scene.focus[e], 64);
            const uint32_t key[2] = {kMvrVsMagic, 1}, magic = kMvrPsMagic;
            memcpy(v + 16, key, 8);
            memcpy(p, views_[2 + e].so, 16);
            memcpy(p + 4, views_[2 + e].scale, 16);
            memcpy(p + 8, &magic, 4);
            memcpy(p + 12, views_[2 + e].viewport, 32);
            vsRows2_[e] = MakeBuffer(dev_, sizeof(v), D3D11_BIND_CONSTANT_BUFFER, v);
            psRows2_[e] = MakeBuffer(dev_, sizeof(p), D3D11_BIND_CONSTANT_BUFFER, p);
        }
        raster_ = NoCull(dev_);
    }

    struct Result {
        std::string refused;  // empty: drawn
        bool ps = false;      // the pixel shader is the reason
        double left = 0;      // outer L and focus L: 0, the same bits, or how far apart
        size_t drawn[2] = {}, different[2] = {};  // pixels of outer R and focus R: more than 1e-3 apart
    };

    Result Run(const Bytes& vsCode, const Bytes& psCode) {
        Result r;
        Bytes v4, v2, p4, p2;
        std::string err;
        MvrVsPatchOptions two = EyesVsOptions();
        two.extraViews = 1;
        two.eyes = false;
        if (!PatchVsForMvr(vsCode.data(), vsCode.size(), EyesVsOptions(), v4, nullptr, &err) ||
            !PatchVsForMvr(vsCode.data(), vsCode.size(), two, v2, nullptr, &err))
            return r.refused = "VS " + err, r;
        const auto a = PatchPsForMvr(psCode.data(), psCode.size(), EyesPsOptions(), p4, nullptr, &err);
        r.ps = a == MvrPsPatchResult::Refused;
        if (r.ps) return r.refused = "PS " + err, r;
        const auto b = PatchPsForMvr(psCode.data(), psCode.size(), EyesPsOptions(false), p2, nullptr, &err);
        r.ps = b == MvrPsPatchResult::Refused;
        if (r.ps) return r.refused = "PS (two views) " + err, r;
        if (a == MvrPsPatchResult::NotNeeded) p4 = psCode;
        if (b == MvrPsPatchResult::NotNeeded) p2 = psCode;
        const auto inputs = ReadSig(vsCode, "ISGN"), outputs = ReadSig(psCode, "OSGN");
        Targets t, ref;
        if (!t.Make(dev_, outputs, kSize, kEyeViews, true) || !ref.Make(dev_, outputs, kSize, 2, true)) return r.refused = "no targets", r;
        const Bindings vb(vsCode), pb(psCode);
        for (const auto& x : pb.textures)
            for (uint32_t v = 0; v < kEyeViews; ++v) tex_.Get(x, x.screen >= 0 ? 100 + 10 * v + x.screen : x.reg);
        auto draw = [&](const Bytes& vs, const Bytes& ps, Targets& to, int eye, UINT views, ID3D11Buffer* vRows, ID3D11Buffer* pRows,
                        const uint32_t (&screens)[kEyeViews]) {
            ComPtr<ID3D11VertexShader> v;
            ComPtr<ID3D11PixelShader> p;
            if (FAILED(dev_->CreateVertexShader(vs.data(), vs.size(), nullptr, &v)) ||
                FAILED(dev_->CreatePixelShader(ps.data(), ps.size(), nullptr, &p)))
                return std::vector<std::vector<uint32_t>>();
            ctx_->ClearState();
            const CD3D11_VIEWPORT vp(0.0f, 0.0f, static_cast<float>(kSize), static_cast<float>(kSize));
            const D3D11_VIEWPORT vps[kEyeViews] = {vp, vp, vp, vp};
            ctx_->RSSetViewports(kEyeViews, vps);
            ctx_->RSSetState(raster_.Get());
            if (!vertices_.Bind(ctx_, vs, inputs)) return std::vector<std::vector<uint32_t>>();
            ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ID3D11Buffer* cbs[14];
            buffers_.Get(eye, cbs);
            cbs[kPatchSlot] = vRows;
            ctx_->VSSetConstantBuffers(0, 14, cbs);
            cbs[kPatchSlot] = pRows;
            ctx_->PSSetConstantBuffers(0, 14, cbs);
            const uint32_t own[kEyeViews] = {};
            tex_.Bind(vb, false, own, 0);
            tex_.Bind(pb, true, screens, views - 1);
            ctx_->VSSetShader(v.Get(), nullptr, 0);
            ctx_->PSSetShader(p.Get(), nullptr, 0);
            to.Clear(ctx_);
            to.Bind(ctx_, to.slices);
            ctx_->DrawInstanced(Vertices::kCount, views, 0, 0);
            return to.Read(ctx_);
        };
        const uint32_t all[kEyeViews] = {0, 1, 2, 3}, l[kEyeViews] = {kOuterL, kFocusL}, rr[kEyeViews] = {kOuterR, kFocusR};
        const auto got = draw(v4, p4, t, 0, kEyeViews, vsRows_.Get(), psRows_.Get(), all),
                   wantL = draw(v2, p2, ref, 0, 2, vsRows2_[0].Get(), psRows2_[0].Get(), l),
                   wantR = draw(v2, p2, ref, 1, 2, vsRows2_[1].Get(), psRows2_[1].Get(), rr);
        if (got.empty() || wantL.empty() || wantR.empty()) return r.refused = "not run", r;
        r.left = std::max(Difference(got[kOuterL], wantL[0]), Difference(got[kFocusL], wantL[1]));
        const float clear = -7;
        for (int focus = 0; focus < 2; ++focus) {
            const auto &a1 = got[focus ? kFocusR : kOuterR], &b1 = wantR[focus];
            for (size_t i = 0; i < b1.size(); i += 4) {
                float x[4], y[4];
                memcpy(x, &a1[i], 16);
                memcpy(y, &b1[i], 16);
                const bool in = x[0] != clear || y[0] != clear || x[3] != clear || y[3] != clear;
                bool apart = false;
                for (int c = 0; c < 4; ++c)
                    apart = apart || (!(std::fabs(x[c] - y[c]) <= 1e-3f * std::max(1.0f, std::fabs(y[c]))) && !(std::isnan(x[c]) && std::isnan(y[c])) &&
                                  memcmp(&x[c], &y[c], 4));
                r.drawn[focus] += in;
                r.different[focus] += in && apart;
            }
        }
        return r;
    }

private:
    ID3D11Device* dev_;
    ID3D11DeviceContext* ctx_;
    Textures& tex_;
    Vertices vertices_;
    SceneBuffers buffers_;
    EyeScene& scene_;
    ViewRows views_[kEyeViews];
    ComPtr<ID3D11Buffer> vsRows_, psRows_, vsRows2_[2], psRows2_[2];
    ComPtr<ID3D11RasterizerState> raster_;
};

struct Pair {
    std::string pass, vs, ps;
    int draws = 0;
};

}  // namespace

int RunEyesPairs(const std::string& dir, const std::string& list, int part, int parts, unsigned onlyVendor, bool verbose) {
    std::vector<Pair> pairs;
    std::ifstream in(list);
    for (std::string line; std::getline(in, line);) {
        std::istringstream s(line);
        Pair p;
        if (s >> p.pass >> p.vs >> p.ps >> p.draws) pairs.push_back(p);
    }
    bool ok = !pairs.empty();
    int cards = 0;
    for (const UINT vendor : {kVendorNvidia, kVendorAmd}) {
        if (onlyVendor && vendor != onlyVendor) continue;
        Card card;
        if (!card.Open(vendor)) continue;
        ++cards;
        EyeScene scene(kPlacements[1], PairRunner::kSize, PairRunner::kSize, 5);
        PairRunner run(card, scene);
        struct Pass {
            int pairs = 0, draws = 0, taken = 0, left = 0, refusedPairs = 0, empty = 0;
            size_t drawn[2] = {}, different[2] = {};
            double worst = 0, leftWorst = 0;
            std::map<std::string, int> refused;  // draws
        };
        std::map<std::string, Pass> passes;
        for (size_t i = 0; i < pairs.size(); ++i) {
            if (static_cast<int>(i % static_cast<size_t>(parts)) != part) continue;
            const Pair& p = pairs[i];
            Pass& s = passes[p.pass];
            ++s.pairs;
            s.draws += p.draws;
            const auto r = run.Run(ReadFile(dir + "/" + p.vs + ".dxbc"), ReadFile(dir + "/" + p.ps + ".dxbc"));
            if (!r.refused.empty()) {
                ++s.refusedPairs;
                s.refused[r.refused] += p.draws;
                ok = ok && r.refused != "not run" && r.refused != "no targets";
                continue;
            }
            s.taken += p.draws;
            s.left += r.left == 0;
            s.leftWorst = std::max(s.leftWorst, r.left);
            s.empty += !r.drawn[0];
            for (int f = 0; f < 2; ++f) s.drawn[f] += r.drawn[f], s.different[f] += r.different[f];
            const double share = r.drawn[0] ? static_cast<double>(r.different[0]) / static_cast<double>(r.drawn[0]) : 0;
            s.worst = std::max(s.worst, share);
            if (r.left > kRounding || (verbose && share > 0.01))
                Out("  %s %s %s: left eye %.2g apart, outer R %zu of %zu pixels differ\n", p.pass.c_str(), p.vs.c_str(), p.ps.c_str(),
                    r.left, r.different[0], r.drawn[0]);
            ok = ok && r.left <= kRounding;
        }
        for (const auto& [name, s] : passes) {
            Out("  %s: %d pairs, %d draws; one pass with four views takes %d pairs, %d draws (%.1f%%); left eye equal bit by bit in %d "
                "pairs, otherwise up to %.2g apart; %d pairs cover no pixel\n", name.c_str(), s.pairs, s.draws, s.pairs - s.refusedPairs, s.taken, 100.0 * s.taken / s.draws, s.left, s.leftWorst, s.empty);
            Out("    right eye, pixels more than 1e-3 apart: outer %zu of %zu (%.3f%%, worst pair %.2f%%), focus %zu of %zu (%.3f%%)\n",
                s.different[0], s.drawn[0], 100.0 * static_cast<double>(s.different[0]) / static_cast<double>(std::max<size_t>(1, s.drawn[0])),
                100 * s.worst, s.different[1], s.drawn[1],
                100.0 * static_cast<double>(s.different[1]) / static_cast<double>(std::max<size_t>(1, s.drawn[1])));
            for (const auto& [why, n] : s.refused) Out("    refused %d draws: %s\n", n, why.c_str());
        }
    }
    return ok && cards ? 0 : 1;
}
