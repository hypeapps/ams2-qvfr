// --eye-consts: the eye constants probe (eye_consts.h) on a real D3D11 device, without the game.
// The constants lie like the engine's: COMMON_BUFFER1 of every draw and COMMON_BUFFER2 of every eye in one large dynamic
// buffer, bound as windows. The right eye's object matrices are the left eye's times one matrix, so the probe must find
// only camera fields different and no error; then one draw with another world matrix, a changed sun colour and a draw of
// one eye only must all be found. RunMeshes: two cars of one mesh with bones in the other order, garbage in the entries no
// vertex or instance uses, and a second camera with another near plane.
#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "draw_probe.h"
#include "eye_consts.h"
#include "smoke_device.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kDraws = 40, kWindow = 512, kCamWindow = 1024, kRing = 1u << 20;

struct M {
    float m[4][4];
};
M Mul(const M& a, const M& b) {
    M r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            double s = 0;
            for (int k = 0; k < 4; ++k) s += (double)a.m[i][k] * b.m[k][j];
            r.m[i][j] = (float)s;
        }
    return r;
}

// The view matrix of an eye `side` metres right of the head, turned by `yaw`.
M View(float side, float yaw) {
    const float c = std::cos(yaw), s = std::sin(yaw);
    const M turn = {{{c, 0, s, 0}, {0, 1, 0, 0}, {-s, 0, c, 0}, {0, 0, 0, 1}}};
    const M move = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {-12.5f, -1.2f, 30.0f, 1}}};
    const M eye = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {-side, 0, 0, 1}}};
    return Mul(Mul(move, turn), eye);
}

struct Setup {
    bool otherWorld = false, otherSun = false, extraDraw = false;
    bool swapped = false;  // the right eye draws objects 4 and 5, two of the same mesh, the other way round
};

// Reads the camera, the sun's colour, worldViewProj and world, as the scene's vertex shaders do.
const char* kVs = R"(
cbuffer COMMON_BUFFER2 : register(b12) {
  row_major float4x4 view; float4 rest0[35]; float4 keyLightColour; float4 rest1[21];
};
cbuffer COMMON_BUFFER1 : register(b13) { row_major float4x4 worldViewProj; float4 encryptionKey; row_major float4x4 world; float4 rest2[20]; };
float4 main(float4 p : POSITION, out float4 o : COLOR) : SV_Position {
  o = float4(mul(p, world).xyz * keyLightColour.x, view[0].x);
  return mul(p, worldViewProj);
}
)";

bool Run(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11DeviceContext1* c1, ID3D11VertexShader* vs, const Setup& s,
         qvfr::eyeconsts::Result& out) {
    const CD3D11_BUFFER_DESC bd(kRing, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
    ComPtr<ID3D11Buffer> ring;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &ring))) return false;
    std::vector<uint8_t> data(kRing);
    const UINT base[2] = {4096, 300 * 1024};  // of each eye's camera window, its draws' windows follow
    for (int e = 0; e < 2; ++e) {
        const M view = View(e ? 0.0605f : 0, 0.4f);
        const M proj = {{{0.8054f, 0, 0, 0}, {0, 0.9651f, 0, 0}, {e ? -0.0891f : 0.0892f, 0, 1, 1}, {0, 0, -0.04f, 0}}};
        uint8_t* cam = data.data() + base[e];
        memcpy(cam, &view, 64);
        memcpy(cam + 128, &proj, 64);
        const float screen[4] = {1, 1, 1.0f / 2368, 1.0f / 1984}, pixels[4] = {2368, 1984, 2368, 1984};
        const float sun[4] = {s.otherSun && e ? 2.0f : 1.0f, 1, 1, 1};
        memcpy(cam + 384, screen, 16);
        memcpy(cam + 464, pixels, 16);
        memcpy(cam + 624, sun, 16);
        cam[1000] = (uint8_t)e;  // past the buffer the shaders declare: not a difference
        for (UINT i = 0; i < kDraws; ++i) {
            const float a = 0.3f * i;
            M world = {{{std::cos(a), 0, std::sin(a), 0}, {0, 1, 0, 0}, {-std::sin(a), 0, std::cos(a), 0}, {12.0f + i, 1, -20.0f + 3 * i, 1}}};
            if (s.otherWorld && e && i == 7) world.m[3][0] += 0.5f;
            const M wv = Mul(world, view), wvp = Mul(wv, proj);
            uint8_t* o = data.data() + base[e] + kCamWindow + i * kWindow;
            memcpy(o, &wvp, 64);
            memcpy(o + 80, &world, 64);
            if (i % 4) memcpy(o + 144, &wv, 64);  // a shader that does not read worldView: the engine leaves zeros
        }
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(ring.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
    memcpy(m.pData, data.data(), data.size());
    ctx->Unmap(ring.Get(), 0);

    qvfr::eyeconsts::TestArm(ctx);
    if (!qvfr::drawprobe::Armed()) return false;
    for (int e = 0; e < 2; ++e) {
        qvfr::eyeconsts::TaskBegin(e, "CPhase1Render");
        ctx->VSSetShader(vs, nullptr, 0);
        UINT first = base[e] / 16, num = kCamWindow / 16;
        c1->VSSetConstantBuffers1(12, 1, ring.GetAddressOf(), &first, &num);
        c1->PSSetConstantBuffers1(12, 1, ring.GetAddressOf(), &first, &num);
        for (UINT i = 0; i < kDraws + (s.extraDraw && !e ? 1 : 0); ++i) {
            const UINT object = s.swapped && e && (i == 4 || i == 5) ? 9 - i : std::min(i, kDraws - 1);
            first = (base[e] + kCamWindow + object * kWindow) / 16;
            num = kWindow / 16;
            c1->VSSetConstantBuffers1(13, 1, ring.GetAddressOf(), &first, &num);
            qvfr::drawprobe::OnDraw(ctx, nullptr, "DrawIndexed", 300 + (i == 5 ? 4 : i), 0);
        }
        qvfr::eyeconsts::TaskEnd();
        qvfr::eyeconsts::TaskBegin(e, "CSSAORender");  // not one of the probed tasks
        qvfr::drawprobe::OnDraw(ctx, nullptr, "Draw", 3, 0);
        qvfr::eyeconsts::TaskEnd();
    }
    out = qvfr::eyeconsts::TestReport();
    ctx->ClearState();
    return out.reports == 1 && !qvfr::drawprobe::Armed();
}

// Like the scene's skinned shaders: the bones and the camera of `view`; with instances, their matrices without the last column.
const char* kMeshVs = R"(
cbuffer Bones : register(b1) { row_major float3x4 boneTransforms[80]; };
cbuffer InstanceDataBuffer : register(b2) { row_major float4x4 InstanceData[40]; };
cbuffer COMMON_BUFFER2 : register(b12) { row_major float4x4 view; row_major float4x4 viewI; row_major float4x4 projMatrix; };
cbuffer COMMON_BUFFER1 : register(b13) { row_major float4x4 worldViewProj; };
cbuffer Mirrors : register(b9) { float4 mirrorsVOffset; };
float4 bones(float4 p : POSITION, uint4 b : BLENDINDICES) : SV_Position {
  float3 q = 0;
  for (int i = 0; i < 4; ++i) q += 0.25 * mul(boneTransforms[b[i]], p);
  return mul(float4(q, 1), worldViewProj) + view[0].x * 0.001;
}
float4 instances(float4 p : POSITION, uint n : SV_InstanceID) : SV_Position {
  return mul(mul(float4(mul(p, InstanceData[n]).xyz, 1), view), projMatrix);
}
float4 plain(float4 p : POSITION) : SV_Position { return mul(p, worldViewProj) + mirrorsVOffset * 0.001; }
)";

constexpr UINT kCars = 6;

// kCars draws of one mesh with three bones, two of them the other way round in the right eye; one draw of two instances;
// then with a second camera one more car; the plain draw between them reads no camera.
bool RunMeshes(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11DeviceContext1* c1, bool wrongBone, qvfr::eyeconsts::Result& out) {
    struct Vertex {
        float p[4];
        uint8_t bone[4];
    };
    const Vertex vertices[4] = {{{0, 0, 0, 1}, {0, 1, 0, 0}}, {{1, 0, 0, 1}, {1, 1, 2, 0}}, {{0, 1, 0, 1}, {2, 0, 0, 0}}, {{0, 0, 1, 1}, {9, 9, 9, 9}}};
    const uint16_t indices[6] = {7, 7, 7, 0, 1, 2};  // the draws start at 3; no index names the vertex of bone 9
    const D3D11_INPUT_ELEMENT_DESC elements[2] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                  {"BLENDINDICES", 0, DXGI_FORMAT_R8G8B8A8_UINT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    ComPtr<ID3D11VertexShader> vs[3];
    ComPtr<ID3D11InputLayout> layout;
    const char* entry[3] = {"bones", "instances", "plain"};
    for (int k = 0; k < 3; ++k) {
        ComPtr<ID3DBlob> code, error;
        if (FAILED(D3DCompile(kMeshVs, strlen(kMeshVs), nullptr, nullptr, nullptr, entry[k], "vs_5_0", 0, 0, &code, &error)) ||
            FAILED(dev->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vs[k]))) {
            printf("  vertex shader %s: %s\n", entry[k], error ? (const char*)error->GetBufferPointer() : "not created");
            return false;
        }
        qvfr::eyeconsts::NoteShader(vs[k].Get(), code->GetBufferPointer(), code->GetBufferSize(), true);
        if (!k && FAILED(dev->CreateInputLayout(elements, 2, code->GetBufferPointer(), code->GetBufferSize(), &layout))) return false;
    }
    qvfr::eyeconsts::NoteLayout(layout.Get(), elements, 2, true);
    ComPtr<ID3D11Buffer> vb, ib, ring;
    const CD3D11_BUFFER_DESC vd(sizeof(vertices), D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_IMMUTABLE);
    const CD3D11_BUFFER_DESC id(sizeof(indices), D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_IMMUTABLE);
    const D3D11_SUBRESOURCE_DATA vi{vertices}, ii{indices};
    std::vector<uint8_t> data(kRing);
    constexpr UINT kCar = 4096;  // object, bones and instances of a draw
    const UINT base[2] = {4096, 300 * 1024};
    const M turn = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}};
    for (int e = 0; e < 2; ++e) {
        const M view = View(e ? 0.0605f : 0, 0.4f);
        for (int k = 0; k < 2; ++k) {
            const float near_ = k ? 0.1f : 0.04f;
            const M proj = {{{0.8054f, 0, 0, 0}, {0, 0.9651f, 0, 0}, {e ? -0.0891f : 0.0892f, 0, 1, 1}, {0, 0, -near_, 0}}};
            uint8_t* cam = data.data() + base[e] + k * kCamWindow;
            memcpy(cam, &view, 64);
            memcpy(cam + 128, &proj, 64);
            const float pixels[4] = {2368, 1984, 2368, 1984};
            memcpy(cam + 464, pixels, 16);
        }
        for (UINT i = 0; i < kCars + 2; ++i) {
            M world = turn;
            world.m[3][0] = 12.0f + 2 * i, world.m[3][1] = 1, world.m[3][2] = -20;
            const float near_ = i == kCars + 1 ? 0.1f : 0.04f;
            const M proj = {{{0.8054f, 0, 0, 0}, {0, 0.9651f, 0, 0}, {e ? -0.0891f : 0.0892f, 0, 1, 1}, {0, 0, -near_, 0}}};
            const M wvp = Mul(Mul(world, view), proj);
            uint8_t* o = data.data() + base[e] + 2 * kCamWindow + i * kCar;
            memcpy(o, &wvp, 64);
            float* bone = (float*)(o + 512);
            for (int b = 0; b < 5; ++b)
                for (int c = 0; c < 12; ++c) bone[b * 12 + c] = b < 3 ? (float)(c % 5 == 0) + 0.01f * i : 1000.0f * e + c;
            if (wrongBone && e && i == 1) bone[2 * 12 + 3] += 0.5f;
            ((float*)(o + 256))[0] = wrongBone && e ? 0.06f : 0.5f;  // mirrorsVOffset
            float* instance = (float*)(o + 1024);
            for (int n = 0; n < 40; ++n)
                for (int c = 0; c < 16; ++c) instance[n * 16 + c] = n < 2 && c % 4 != 3 ? (float)n + c : 77.0f * e + c;
        }
    }
    const CD3D11_BUFFER_DESC bd(kRing, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
    const D3D11_SUBRESOURCE_DATA ri{data.data()};
    if (FAILED(dev->CreateBuffer(&vd, &vi, &vb)) || FAILED(dev->CreateBuffer(&id, &ii, &ib)) || FAILED(dev->CreateBuffer(&bd, &ri, &ring)))
        return false;
    const UINT stride = sizeof(Vertex), zero = 0;
    ctx->IASetInputLayout(layout.Get());
    ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &zero);
    ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
    qvfr::eyeconsts::TestArm(ctx);
    for (int e = 0; e < 2; ++e) {
        auto window = [&](UINT slot, UINT at, UINT bytes) {
            const UINT first = (base[e] + at) / 16, num = bytes / 16;
            c1->VSSetConstantBuffers1(slot, 1, ring.GetAddressOf(), &first, &num);
        };
        auto draw = [&](int shader, UINT object, const char* kind, UINT count, UINT start, UINT first) {
            const UINT at = 2 * kCamWindow + object * kCar;
            ctx->VSSetShader(vs[shader].Get(), nullptr, 0);
            window(13, at, 512);
            window(1, at + 512, 256);
            window(2, at + 1024, 2560);
            qvfr::drawprobe::OnDraw(ctx, nullptr, kind, count, start, first, 0);
        };
        qvfr::eyeconsts::TaskBegin(e, "CPhase1Render");
        window(12, 0, kCamWindow);
        for (UINT i = 0; i < kCars - 1; ++i) draw(0, e && i < 2 ? 1 - i : i, "DrawIndexed", 3, 3, 3);
        draw(1, kCars, "DrawIndexedInstanced", 3, 2, 3);
        window(12, kCamWindow, kCamWindow);
        draw(0, kCars + 1, "DrawIndexed", 3, 3, 3);
        window(12, 0, kCamWindow);
        window(9, 2 * kCamWindow + (kCars + 1) * kCar + 256, 256);
        draw(2, kCars + 1, "DrawIndexed", 3, 3, 3);
        qvfr::eyeconsts::TaskEnd();
    }
    out = qvfr::eyeconsts::TestReport();
    ctx->ClearState();
    return out.reports == 1;
}

}  // namespace

int RunEyeConsts() {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11DeviceContext1> c1;
    bool debugLayer = false;
    if (!OpenSmokeDevice(dev, ctx, debugLayer) || FAILED(ctx.As(&c1))) return 1;
    ComPtr<ID3D11InfoQueue> info;
    if (debugLayer) dev.As(&info);
    bool ok = true;
    auto check = [&](bool good, const char* what) {
        printf("  %s: %s\n", what, good ? "OK" : "WRONG");
        ok = ok && good;
    };
    ComPtr<ID3DBlob> code, error;
    ComPtr<ID3D11VertexShader> vs;
    if (FAILED(D3DCompile(kVs, strlen(kVs), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &code, &error)) ||
        FAILED(dev->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vs))) {
        printf("  vertex shader: %s\n", error ? (const char*)error->GetBufferPointer() : "not created");
        return 1;
    }
    qvfr::eyeconsts::NoteShader(vs.Get(), code->GetBufferPointer(), code->GetBufferSize(), true);
    qvfr::eyeconsts::Result r;
    check(!qvfr::drawprobe::Armed(), "off before the probe");
    check(Run(dev.Get(), ctx.Get(), c1.Get(), vs.Get(), {}, r), "probe of two equal eyes ran");
    printf("  pairs %zu, unpaired %zu, camera fields %zu, other fields %zu, worldView in %zu, error %.2g m, %.4f / %.4f px\n",
           r.pairs, r.unpaired, r.cameraFields, r.otherFields, r.worldViews, r.worldViewError, r.pixelsView, r.pixelsClip);
    check(r.pairs == kDraws && r.unpaired == 0, "both eyes draw the same list");
    check(r.cameraFields == 2 && r.otherFields == 0, "only view and projMatrix differ");
    check(r.worldViews == kDraws * 3 / 4 && r.worldViewError < 1e-4 && r.worldDiffers == 0, "worldView_R = worldView_L * E");
    check(r.pixelsView < 0.05 && r.pixelsClip < 0.05 && r.eSpread == 0, "the right eye's vertices stay in place");
    printf("  by what the shader reads: %zu pairs, %zu moved, %zu alone, %zu cameras, %.4f px\n", r.readPairs, r.readMoved, r.readAlone,
           r.cameras, r.pixelsPatch);
    check(r.readPairs == kDraws && r.readEqual == kDraws && !r.readMoved && !r.readAlone && r.cameras == 1,
          "every draw has its pair, one camera");
    check(r.pixelsPatch < 0.05, "the shader patch's matrices keep the right eye's vertices in place");
    Setup swapped;
    swapped.swapped = true;
    check(Run(dev.Get(), ctx.Get(), c1.Get(), vs.Get(), swapped, r), "probe of another order ran");
    printf("  position from clip %.1f px; by what the shader reads: %zu pairs, %zu moved, %zu alone, %.4f px\n", r.pixelsClip, r.readPairs,
           r.readMoved, r.readAlone, r.pixelsPatch);
    check(r.pixelsClip > 1 && r.readEqual == kDraws && r.readMoved == 2 && !r.readAlone && r.pixelsPatch < 0.05,
          "two draws the other way round are paired by their constants");
    Setup changed;
    changed.otherWorld = changed.otherSun = changed.extraDraw = true;
    check(Run(dev.Get(), ctx.Get(), c1.Get(), vs.Get(), changed, r), "probe of different eyes ran");
    printf("  pairs %zu, unpaired %zu, camera fields %zu, other fields %zu, world differs in %zu, error %.2g m, %.4f / %.4f px\n",
           r.pairs, r.unpaired, r.cameraFields, r.otherFields, r.worldDiffers, r.worldViewError, r.pixelsView, r.pixelsClip);
    check(r.pairs == kDraws && r.unpaired == 1, "the left eye's extra draw found");
    check(r.otherFields == 1, "the changed sun colour found");
    check(r.readAlone == 1 && r.readPairs == kDraws && r.readEqual == 0, "the sun colour every draw reads differs in every pair");
    check(r.worldDiffers == 1 && r.worldViewError > 0.4 && r.pixelsView > 1 && r.pixelsClip > 1, "the other world matrix found");
    for (const bool wrongBone : {false, true}) {
        check(RunMeshes(dev.Get(), ctx.Get(), c1.Get(), wrongBone, r), "probe of meshes with bones ran");
        printf("  %zu pairs, %zu moved, %zu equal, %zu of them with other unused entries, %zu constants differ, %zu cameras, %zu stale, "
               "%zu meshes not read, %.4f px\n", r.readPairs, r.readMoved, r.readEqual, r.readUnused, r.readDiffs, r.cameras, r.stale,
               r.readNoMesh, r.pixelsPatch);
        check(r.readPairs == kCars + 2 && !r.readAlone && !r.readNoMesh && r.readMoved == 2, "the cars are paired by their place");
        check(r.pixelsPatch < 0.05, "each camera's matrices keep the right eye's vertices in place");
        check(r.watchedReads == 1 && r.watchedEqual == (wrongBone ? 0u : 1u), "the watched constant is counted, equal or not");
        check(r.cameras == 2 && r.stale == 1, "the second camera and the draw with an old window found");
        if (wrongBone)
            check(r.readEqual == kCars && r.readDiffs == 2, "another bone that the mesh uses and the mirrors' constant are found");
        else
            check(r.readEqual == kCars + 2 && r.readUnused == kCars + 1 && !r.readDiffs, "entries nobody uses do not count");
    }
    if (info) {
        UINT64 bad = 0;
        for (UINT64 i = 0, n = info->GetNumStoredMessages(); i < n; ++i) {
            SIZE_T len = 0;
            info->GetMessage(i, nullptr, &len);
            std::vector<char> buf(len);
            auto* msg = (D3D11_MESSAGE*)buf.data();
            if (FAILED(info->GetMessage(i, msg, &len)) || msg->Severity > D3D11_MESSAGE_SEVERITY_WARNING) continue;
            if (!bad++) printf("  [d3d11 debug] %.*s\n", (int)msg->DescriptionByteLength, msg->pDescription);
        }
        check(bad == 0, "no debug layer messages");
    }
    printf("Eye constants: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
