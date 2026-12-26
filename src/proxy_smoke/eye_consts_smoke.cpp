// --eye-consts: the eye constants probe (eye_consts.h) on a real D3D11 device, without the game.
// The constants lie like the engine's: COMMON_BUFFER1 of every draw and COMMON_BUFFER2 of every eye in one large dynamic
// buffer, bound as windows. The right eye's object matrices are the left eye's times one matrix, so the probe must find
// only camera fields different and no error; then one draw with another world matrix, a changed sun colour and a draw of
// one eye only must all be found.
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
};

bool Run(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11DeviceContext1* c1, const Setup& s, qvfr::eyeconsts::Result& out) {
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
        const float screen[4] = {2368, 1984, 1.0f / 2368, 1.0f / 1984}, sun[4] = {s.otherSun && e ? 2.0f : 1.0f, 1, 1, 1};
        memcpy(cam + 384, screen, 16);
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
        UINT first = base[e] / 16, num = kCamWindow / 16;
        c1->VSSetConstantBuffers1(12, 1, ring.GetAddressOf(), &first, &num);
        c1->PSSetConstantBuffers1(12, 1, ring.GetAddressOf(), &first, &num);
        for (UINT i = 0; i < kDraws + (s.extraDraw && !e ? 1 : 0); ++i) {
            first = (base[e] + kCamWindow + std::min(i, kDraws - 1) * kWindow) / 16;
            num = kWindow / 16;
            c1->VSSetConstantBuffers1(13, 1, ring.GetAddressOf(), &first, &num);
            qvfr::drawprobe::OnDraw(ctx, nullptr, "DrawIndexed", 300 + i, 0);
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
    qvfr::eyeconsts::Result r;
    check(!qvfr::drawprobe::Armed(), "off before the probe");
    check(Run(dev.Get(), ctx.Get(), c1.Get(), {}, r), "probe of two equal eyes ran");
    printf("  pairs %zu, unpaired %zu, camera fields %zu, other fields %zu, worldView in %zu, error %.2g m, %.4f / %.4f px\n",
           r.pairs, r.unpaired, r.cameraFields, r.otherFields, r.worldViews, r.worldViewError, r.pixelsView, r.pixelsClip);
    check(r.pairs == kDraws && r.unpaired == 0, "both eyes draw the same list");
    check(r.cameraFields == 2 && r.otherFields == 0, "only view and projMatrix differ");
    check(r.worldViews == kDraws * 3 / 4 && r.worldViewError < 1e-4 && r.worldDiffers == 0, "worldView_R = worldView_L * E");
    check(r.pixelsView < 0.05 && r.pixelsClip < 0.05 && r.eSpread == 0, "the right eye's vertices stay in place");
    Setup changed;
    changed.otherWorld = changed.otherSun = changed.extraDraw = true;
    check(Run(dev.Get(), ctx.Get(), c1.Get(), changed, r), "probe of different eyes ran");
    printf("  pairs %zu, unpaired %zu, camera fields %zu, other fields %zu, world differs in %zu, error %.2g m, %.4f / %.4f px\n",
           r.pairs, r.unpaired, r.cameraFields, r.otherFields, r.worldDiffers, r.worldViewError, r.pixelsView, r.pixelsClip);
    check(r.pairs == kDraws && r.unpaired == 1, "the left eye's extra draw found");
    check(r.otherFields == 1, "the changed sun colour found");
    check(r.worldDiffers == 1 && r.worldViewError > 0.4 && r.pixelsView > 1 && r.pixelsClip > 1, "the other world matrix found");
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
