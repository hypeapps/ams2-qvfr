#include "lights.h"

#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common.h"
#include "constant_reads.h"
#include "dxbc.h"
#include "tokens.h"

namespace qvfr::lights {

std::atomic<bool> g_active{false};

namespace {

using Microsoft::WRL::ComPtr;

struct LightPs {
    char sum[40] = "";
    std::vector<uint8_t> bytes;
    uint32_t lightPosSlot = 0;
    uint32_t lightPosReg = 0;
    bool hasLightPosReg = false;
    ComPtr<ID3D11PixelShader> cockpitTwin;
    bool twinFailed = false;
};

std::mutex g_m;
std::unordered_map<ID3D11PixelShader*, std::shared_ptr<LightPs>> g_ps;

std::atomic<bool> g_enabled{false};
std::atomic<DWORD> g_phase2Tid{0};
bool g_inPhase2 = false;

bool g_restorePs = false;
ComPtr<ID3D11PixelShader> g_origPs;
bool g_loggedCockpit = false;

void UpdateActive() {
    const bool on = Cfg().cockpitLightFix;
    g_enabled.store(on, std::memory_order_relaxed);
    g_active.store(on && g_inPhase2, std::memory_order_relaxed);
}

// Patches unshadowed deferred-light pixel shaders to fade out diffuse (o0.xyz) and specular (o1.xyz)
// inside the cockpit (view-space depth 1.5..2.1 m), stopping rear headlights from bleeding through the
// seat/bulkhead onto the dash, wheel, and pedals while keeping overhead track lamps (worldDeltaY >= 2.5 m)
// and shadowed headlights untouched.
ID3D11PixelShader* GetCockpitTwin(ID3D11Device* dev, LightPs& info) {
    if (info.cockpitTwin) return info.cockpitTwin.Get();
    if (info.twinFailed || info.bytes.empty() || !info.hasLightPosReg) return nullptr;
    std::vector<dxbc::Chunk> chunks;
    if (!dxbc::Parse(info.bytes.data(), info.bytes.size(), chunks, nullptr)) {
        info.twinFailed = true;
        return nullptr;
    }
    dxbc::Chunk* shex = dxbc::Find(chunks, dxbc::FourCC('S', 'H', 'E', 'X'));
    if (!shex) shex = dxbc::Find(chunks, dxbc::FourCC('S', 'H', 'D', 'R'));
    if (!shex || shex->data.size() < 8 || (shex->data.size() & 3)) {
        info.twinFailed = true;
        return nullptr;
    }
    using namespace dxbc::tokens;
    const size_t nTok = shex->data.size() / 4;
    std::vector<uint32_t> in(nTok);
    memcpy(in.data(), shex->data.data(), shex->data.size());

    // Find dcl_temps to allocate one fresh temp register rT, and verify cb12 (COMMON_BUFFER2 viewI) is declared.
    uint32_t tempCount = 0;
    size_t dclTempsAt = 0;
    bool hasCb12 = false;
    for (size_t i = 2; i < nTok;) {
        const uint32_t len = InstrLength(in.data() + i, nTok - i);
        if (!len || i + len > nTok) {
            info.twinFailed = true;
            return nullptr;
        }
        const uint32_t op = Opcode(in[i]);
        if (op == kOpDclTemps && len >= 2) {
            tempCount = in[i + 1];
            dclTempsAt = i;
        } else if (op == kOpDclConstantBuffer && len >= 4 && in[i + 2] == 12u && in[i + 3] >= 7u) {
            hasCb12 = true;
        } else if (!IsDeclaration(op)) {
            break;
        }
        i += len;
    }
    if (!dclTempsAt || tempCount >= 31 || !hasCb12) {
        info.twinFailed = true;
        return nullptr;
    }
    const uint32_t rT = tempCount;
    const auto fbits = [](float f) {
        uint32_t u = 0;
        memcpy(&u, &f, 4);
        return u;
    };

    std::vector<uint32_t> out;
    out.reserve(nTok + 64);
    out.push_back(in[0]);
    out.push_back(0);  // patched with final token count below
    bool initEmitted = false;
    bool depthCaptured = false;
    int outputsScaled = 0;

    for (size_t i = 2; i < nTok;) {
        const uint32_t len = InstrLength(in.data() + i, nTok - i);
        if (!len || i + len > nTok) {
            info.twinFailed = true;
            return nullptr;
        }
        const uint32_t op = Opcode(in[i]);
        if (i == dclTempsAt) {
            out.push_back(in[i]);
            out.push_back(tempCount + 1);
            i += len;
            continue;
        }
        if (!initEmitted && !IsDeclaration(op)) {
            initEmitted = true;
            // mov rT.x, l(1.0f)
            out.push_back(kOpMov | (5u << 24));
            out.push_back(Dst(kOperandTemp, 1u));
            out.push_back(rT);
            out.push_back(kSrcImm1);
            out.push_back(kFloatOne);
        }

        // Replace `mov o0.xyz, rS` / `mov o1.xyz, rS` with `mul oN.xyz, rS, rT.xxxx`.
        if (op == kOpMov && len == 5) {
            const uint32_t dTok = in[i + 1], dIdx = in[i + 2];
            const uint32_t sTok = in[i + 3], sIdx = in[i + 4];
            const uint32_t dType = (dTok >> 12) & 0xFF;
            const uint32_t dMask = (dTok >> 4) & 0xF;
            const uint32_t sType = (sTok >> 12) & 0xFF;
            if (dType == 2u /*kOperandOutput*/ && (dIdx == 0 || dIdx == 1) && dMask == 0x7u &&
                sType == kOperandTemp && !(sTok & 0x80000000u)) {
                out.push_back(kOpMul | (in[i] & (1u << 13)) | (7u << 24));
                out.push_back(dTok);
                out.push_back(dIdx);
                out.push_back(sTok);
                out.push_back(sIdx);
                out.push_back(Src(kOperandTemp, Swz(0, 0, 0, 0)));
                out.push_back(rT);
                ++outputsScaled;
                i += len;
                continue;
            }
        }

        out.insert(out.end(), in.begin() + (ptrdiff_t)i, in.begin() + (ptrdiff_t)(i + len));

        // Capture normalized view-space depth right after `div rD.c, rA.a, v2.w`.
        if (!depthCaptured && op == kOpDiv && len == 7) {
            const uint32_t dTok = in[i + 1], dIdx = in[i + 2];
            const uint32_t s1Tok = in[i + 5], s1Idx = in[i + 6];
            const uint32_t dType = (dTok >> 12) & 0xFF;
            const uint32_t dMask = (dTok >> 4) & 0xF;
            const uint32_t s1Type = (s1Tok >> 12) & 0xFF;
            const uint32_t s1Comp = (s1Tok >> 4) & 0x3;
            if (dType == kOperandTemp && s1Type == kOperandInput && s1Idx == 2u && s1Comp == 3u &&
                (dMask == 1u || dMask == 2u || dMask == 4u || dMask == 8u)) {
                const uint32_t comp = dMask == 1u ? 0u : dMask == 2u ? 1u : dMask == 4u ? 2u : 3u;
                // mul rT.x, rD.comp, v2.z  -> exact view-space Z in meters
                out.push_back(kOpMul | (in[i] & (1u << 13)) | (7u << 24));
                out.push_back(Dst(kOperandTemp, 1u));
                out.push_back(rT);
                out.push_back(Select1(kOperandTemp, comp));
                out.push_back(dIdx);
                out.push_back(Select1(kOperandInput, 2u));  // v2.z
                out.push_back(2u);
                // mad_sat rT.x, |rT.x|, l(1/0.6), l(-1.5/0.6) -> 0 at <=1.5m (dash/wheel/pedals), 1 at >=2.1m
                constexpr uint32_t kSat = 1u << 13;
                constexpr uint32_t kOpMax = 0x34u;
                constexpr uint32_t kSrcCbY = 2u | (2u << 2) | (1u << 4) | (8u << 12) | (2u << 20);  // cb#[#].y
                constexpr uint32_t kSrcCbZ = 2u | (2u << 2) | (2u << 4) | (8u << 12) | (2u << 20);  // cb#[#].z
                out.push_back(kOpMad | kSat | (10u << 24));
                out.push_back(Dst(kOperandTemp, 1u));
                out.push_back(rT);
                out.push_back(Select1(kOperandTemp, 0u) | 0x80000000u);  // extended operand follows
                out.push_back(0x81u);  // D3D10_SB_OPERAND_MODIFIER_ABS
                out.push_back(rT);
                out.push_back(kSrcImm1);
                out.push_back(fbits(1.0f / 0.6f));
                out.push_back(kSrcImm1);
                out.push_back(fbits(-1.5f / 0.6f));
                // True world-space height of light above camera (head-pitch/roll/yaw invariant):
                // worldDeltaY = lightViewPos.x * viewI[0].y + lightViewPos.y * viewI[1].y + lightViewPos.z * viewI[2].y
                // (COMMON_BUFFER2 = cb12, row_major viewI = cb12[4..7])
                out.push_back(kOpMul | (9u << 24));
                out.push_back(Dst(kOperandTemp, 2u));
                out.push_back(rT);
                out.push_back(kSrcCbX);
                out.push_back(info.lightPosSlot);
                out.push_back(info.lightPosReg);
                out.push_back(kSrcCbY);
                out.push_back(12u);
                out.push_back(4u);

                out.push_back(kOpMad | (11u << 24));
                out.push_back(Dst(kOperandTemp, 2u));
                out.push_back(rT);
                out.push_back(kSrcCbY);
                out.push_back(info.lightPosSlot);
                out.push_back(info.lightPosReg);
                out.push_back(kSrcCbY);
                out.push_back(12u);
                out.push_back(5u);
                out.push_back(Select1(kOperandTemp, 1u));
                out.push_back(rT);

                out.push_back(kOpMad | (11u << 24));
                out.push_back(Dst(kOperandTemp, 2u));
                out.push_back(rT);
                out.push_back(kSrcCbZ);
                out.push_back(info.lightPosSlot);
                out.push_back(info.lightPosReg);
                out.push_back(kSrcCbY);
                out.push_back(12u);
                out.push_back(6u);
                out.push_back(Select1(kOperandTemp, 1u));
                out.push_back(rT);

                // mad_sat rT.y, rT.y, l(1.0), l(-1.5) -> 0 for car headlights (<=1.5m above eye), 1 for overhead lamps (>=2.5m)
                out.push_back(kOpMad | kSat | (9u << 24));
                out.push_back(Dst(kOperandTemp, 2u));
                out.push_back(rT);
                out.push_back(Select1(kOperandTemp, 1u));
                out.push_back(rT);
                out.push_back(kSrcImm1);
                out.push_back(kFloatOne);
                out.push_back(kSrcImm1);
                out.push_back(fbits(-1.5f));

                // max rT.x, rT.x, rT.y
                out.push_back(kOpMax | (7u << 24));
                out.push_back(Dst(kOperandTemp, 1u));
                out.push_back(rT);
                out.push_back(Select1(kOperandTemp, 0u));
                out.push_back(rT);
                out.push_back(Select1(kOperandTemp, 1u));
                out.push_back(rT);
                depthCaptured = true;
            }
        }
        i += len;
    }

    if (!depthCaptured || outputsScaled == 0) {
        Log("Lights: cockpit depth patch skipped for %s (depth=%d, outputs=%d)",
            info.sum, (int)depthCaptured, outputsScaled);
        info.twinFailed = true;
        return nullptr;
    }
    out[1] = (uint32_t)out.size();
    shex->data.resize(out.size() * 4);
    memcpy(shex->data.data(), out.data(), shex->data.size());

    std::vector<uint8_t> patched = dxbc::Build(chunks);
    if (FAILED(dev->CreatePixelShader(patched.data(), patched.size(), nullptr, &info.cockpitTwin))) {
        Log("Lights: WARNING: CreatePixelShader failed for cockpit twin %s", info.sum);
        info.twinFailed = true;
        return nullptr;
    }
    Log("Lights: created cockpit headlight-fix twin PS %s (1.5..2.1m fade, overhead lamps kept, %d outputs)",
        info.sum, outputsScaled);
    return info.cockpitTwin.Get();
}

}  // namespace

void OnPixelShaderMade(ID3D11PixelShader* ps, const void* code, size_t len) {
    if (!ps || !code || len < 32) return;
    {
        std::lock_guard lock(g_m);
        g_ps.erase(ps);
    }
    const auto* p = static_cast<const char*>(code);
    bool maybeLight = false;
    for (size_t i = 0; i + 12 <= len; ++i) {
        if (memcmp(p + i, "lightViewPos", 12) == 0) {
            maybeLight = true;
            break;
        }
    }
    if (!maybeLight) return;

    std::vector<dxbc::ConstantRead> reads;
    if (!dxbc::ReadConstants(code, len, reads)) return;

    bool hasLightViewPos = false;
    bool hasLightColour = false;
    bool readsShadowMat = false;
    uint32_t lightPosSlot = 0;
    uint32_t lightPosAt = 0;
    for (const dxbc::ConstantRead& r : reads) {
        if (r.name == "lightViewPos" && !hasLightViewPos) {
            hasLightViewPos = true;
            lightPosSlot = r.slot;
            lightPosAt = r.at;
        }
        if (r.name == "lightColour") hasLightColour = true;
        if (r.name == "cShadowMatrix" || r.name == "cShadowMatrices") readsShadowMat = true;
    }
    if (!hasLightViewPos || !hasLightColour || readsShadowMat) return;

    uint32_t s[4];
    memcpy(s, static_cast<const uint8_t*>(code) + 4, sizeof(s));

    auto info = std::make_shared<LightPs>();
    snprintf(info->sum, sizeof(info->sum), "%08x-%08x-%08x-%08x", s[0], s[1], s[2], s[3]);
    info->bytes.assign(static_cast<const uint8_t*>(code), static_cast<const uint8_t*>(code) + len);
    if ((lightPosAt & 15u) == 0) {
        info->lightPosSlot = lightPosSlot;
        info->lightPosReg = lightPosAt / 16u;
        info->hasLightPosReg = true;
    }
    std::lock_guard lock(g_m);
    g_ps[ps] = std::move(info);
}

void OnFrameStart() { UpdateActive(); }

bool Enabled() { return g_enabled.load(std::memory_order_relaxed); }

void BeginPhase2() {
    g_phase2Tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    g_inPhase2 = true;
    UpdateActive();
}

void EndPhase2() {
    g_inPhase2 = false;
    g_phase2Tid.store(0, std::memory_order_relaxed);
    UpdateActive();
}

void BeforeDraw(ID3D11DeviceContext* c) {
    if (GetCurrentThreadId() != g_phase2Tid.load(std::memory_order_relaxed) || !g_inPhase2) return;
    if (!Cfg().cockpitLightFix) return;

    ComPtr<ID3D11PixelShader> ps;
    c->PSGetShader(&ps, nullptr, nullptr);
    if (!ps) return;

    std::shared_ptr<LightPs> info;
    {
        std::lock_guard lock(g_m);
        auto it = g_ps.find(ps.Get());
        if (it != g_ps.end()) info = it->second;
    }
    if (!info) return;

    ID3D11PixelShader* twin = info->cockpitTwin.Get();
    if (!twin && !info->twinFailed) {
        ComPtr<ID3D11Device> dev;
        c->GetDevice(&dev);
        if (dev) twin = GetCockpitTwin(dev.Get(), *info);
    }
    if (twin) {
        if (!g_loggedCockpit) {
            g_loggedCockpit = true;
            Log("Lights: cockpit_light_fix active on light PS %s", info->sum);
        }
        g_origPs = ps;
        c->PSSetShader(twin, nullptr, 0);
        g_restorePs = true;
    }
}

void AfterDraw(ID3D11DeviceContext* c) {
    if (GetCurrentThreadId() != g_phase2Tid.load(std::memory_order_relaxed)) return;
    if (g_restorePs) {
        g_restorePs = false;
        c->PSSetShader(g_origPs.Get(), nullptr, 0);
        g_origPs.Reset();
    }
}

void Shutdown() {
    g_enabled.store(false, std::memory_order_relaxed);
    g_active.store(false, std::memory_order_relaxed);
    g_phase2Tid.store(0, std::memory_order_relaxed);
    g_inPhase2 = false;
    g_restorePs = false;
    g_origPs.Reset();
    g_loggedCockpit = false;
    std::lock_guard lock(g_m);
    g_ps.clear();
}

}  // namespace qvfr::lights
