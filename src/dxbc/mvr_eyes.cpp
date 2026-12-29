#include "mvr_eyes.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>

#include "tokens.h"

namespace qvfr::dxbc {

using namespace tokens;

const std::vector<std::string> kEyeRefusedConstants = {
    "prevView", "prevProjMatrix", "prevViewProj", "prevWorldView", "prevWorldViewProj", "prevViewProjThirdRow",
    "prevViewProjEnv", "prevViewProjCars", "cProjectionTanAngles", "lightViewPos", "lightViewDirection", "lightViewProj",
    "sunScreenPos", "position_xform", "test_worldPosition", "view_matrix", "viewproj_matrix", "viewproj_matrix_2D"};

const std::vector<std::string> kEyeRefusedTextures = {
    "inputSrcTextureMap_tex", "inputSrcTextureAMap_tex", "inputSrcTextureBMap_tex", "offscreenParticlesMap_tex",
    "motionBlurMap_tex", "godRayMaskMap_tex", "sunlightMaskMap_tex", "lightrayTextureMap_tex", "visibilityMap_tex",
    "sceneInputTex_tex", "sceneInputMap_tex", "sSceneSampler_tex", "sAccumulatedDistortionSampler_tex",
    "sAccumulatedDistortionNormalSampler_tex", "linearDepthInputTex_tex", "SSAOMap_tex"};

namespace {

constexpr const char *kCameraBuffer = "COMMON_BUFFER2", *kObjectBuffer = "COMMON_BUFFER1";
struct CameraField {
    const char* name;
    uint32_t row, rows, size;  // size in bytes
};
constexpr CameraField kCameraFields[] = {{"view", kEyeView, 4, 64},         {"viewI", kEyeViewI, 4, 64},
                                         {"projMatrix", kEyeProj, 4, 64},   {"viewProj", kEyeViewProj, 4, 64},
                                         {"viewProjI", kEyeViewProjI, 4, 64}, {"worldCameraPos", kEyeCameraPos, 1, 12}};

// Keeps the driver from computing the same matrix differently in two shaders: the forward pass tests its depth against
// the G-buffer's.
constexpr uint32_t Precise(uint32_t mask) { return mask << 19; }

void SetErr(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

using D3 = double[3][3];
bool Inverse3(const D3 a, D3 out) {
    const double c00 = a[1][1] * a[2][2] - a[1][2] * a[2][1], c01 = a[1][2] * a[2][0] - a[1][0] * a[2][2],
                 c02 = a[1][0] * a[2][1] - a[1][1] * a[2][0];
    const double det = a[0][0] * c00 + a[0][1] * c01 + a[0][2] * c02;
    if (!(std::fabs(det) > 1e-12)) return false;
    const double k = 1 / det;
    out[0][0] = c00 * k, out[1][0] = c01 * k, out[2][0] = c02 * k;
    out[0][1] = (a[0][2] * a[2][1] - a[0][1] * a[2][2]) * k;
    out[1][1] = (a[0][0] * a[2][2] - a[0][2] * a[2][0]) * k;
    out[2][1] = (a[0][1] * a[2][0] - a[0][0] * a[2][1]) * k;
    out[0][2] = (a[0][1] * a[1][2] - a[0][2] * a[1][1]) * k;
    out[1][2] = (a[0][2] * a[1][0] - a[0][0] * a[1][2]) * k;
    out[2][2] = (a[0][0] * a[1][1] - a[0][1] * a[1][0]) * k;
    return true;
}
void Mul3(const D3 a, const D3 b, D3 out) {
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) out[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
}

}  // namespace

bool MakeEyeMatrices(const float viewL[16], const float projL[16], const float viewR[16], const float projR[16],
                     EyeMatrices& out) {
    // From view space (x, y, z) to clip (x, y, w): the depth column is left out and stays the left eye's.
    constexpr int kXyw[3] = {0, 1, 3};
    D3 vl, vr, kl, kr, vli, kli, e, back, m;
    double tl[3], tr[3], t[3], pz[3];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            vl[i][j] = viewL[4 * i + j], vr[i][j] = viewR[4 * i + j];
            kl[i][j] = projL[4 * i + kXyw[j]], kr[i][j] = projR[4 * i + kXyw[j]];
        }
        tl[i] = viewL[12 + i], tr[i] = viewR[12 + i];
        pz[i] = projL[4 * i + 2];
        if (projL[12 + kXyw[i]] != 0 || projR[12 + kXyw[i]] != 0) return false;
    }
    for (int i = 0; i < 4; ++i)
        if (projL[4 * i + 2] != projR[4 * i + 2]) return false;
    if (!Inverse3(vl, vli) || !Inverse3(kl, kli)) return false;
    // E = view_L^-1 * view_R: v_R = v_L * e + t
    Mul3(vli, vr, e);
    for (int j = 0; j < 3; ++j) t[j] = tr[j] - (tl[0] * e[0][j] + tl[1] * e[1][j] + tl[2] * e[2][j]);
    Mul3(kli, e, back);
    Mul3(back, kr, m);  // clip_L.xyw to clip_R.xyw
    memset(&out, 0, sizeof(out));
    for (int j = 0; j < 3; ++j) {
        double offset = 0;
        for (int i = 0; i < 3; ++i) {
            out.clip[kXyw[j]][kXyw[i]] = static_cast<float>(m[i][j]);
            offset += t[i] * kr[i][j];
            out.view[j][i] = static_cast<float>(e[i][j]);
        }
        out.clipOffset[kXyw[j]] = static_cast<float>(offset);
        out.view[j][3] = static_cast<float>(t[j]);
    }
    // Depth: the left eye's plus the change of the view space position in the depth column.
    out.clip[2][2] = 1;
    double offset = 0;
    for (int k = 0; k < 3; ++k) {
        double d = 0;
        for (int i = 0; i < 3; ++i) d += (back[k][i] - kli[k][i]) * pz[i];
        out.clip[2][kXyw[k]] = static_cast<float>(d);
        offset += t[k] * pz[k];
    }
    out.clipOffset[2] = static_cast<float>(offset);
    return true;
}

int EyeConstants::Find(uint32_t slot, uint32_t reg) const {
    for (size_t i = 0; i < regs_.size(); ++i)
        if (regs_[i].slot == slot && regs_[i].reg == reg) return static_cast<int>(i);
    return -1;
}

uint32_t EyeConstants::CameraRegs() const {
    return static_cast<uint32_t>(
        std::count_if(regs_.begin(), regs_.end(), [](const Reg& r) { return r.kind == Kind::Camera; }));
}

bool EyeConstants::Scan(std::vector<Chunk>& chunks, const std::vector<uint32_t>& program, size_t firstInstr,
                        const Options& opt, std::string* err) {
    opt_ = opt;
    regs_.clear();
    std::vector<ConstantVariable> vars;
    std::string why;
    const bool reflection = ReadConstantVariables(chunks, vars, &why);
    if (!reflection && !why.empty()) return SetErr(err, why), false;
    auto refused = [](const ConstantVariable& v) {
        return std::find(kEyeRefusedConstants.begin(), kEyeRefusedConstants.end(), v.name) != kEyeRefusedConstants.end();
    };
    auto camera = [](const ConstantVariable& v) -> const CameraField* {
        if (v.buffer == kCameraBuffer)
            for (const CameraField& f : kCameraFields)
                if (v.name == f.name) return &f;
        return nullptr;
    };
    auto object = [](const ConstantVariable& v) {
        return v.buffer == kObjectBuffer && (v.name == "worldViewProj" || v.name == "worldView");
    };
    std::vector<Operand> ops;
    for (size_t pc = firstInstr; pc < program.size();) {
        const uint32_t op = Opcode(program[pc]), len = InstrLength(&program[pc], program.size() - pc);
        if (len == 0 || pc + len > program.size()) return SetErr(err, "bad instruction length"), false;
        const std::vector<uint32_t> ins(program.begin() + pc, program.begin() + pc + len);
        pc += len;
        if (op == kOpCustomData || IsDeclaration(op)) continue;
        OperandParser p;
        if (!ParseInstruction(ins, ops, p))
            return SetErr(err, "cannot parse the operands of opcode " + std::to_string(op)), false;
        if (p.nestedConstant) return SetErr(err, "a constant inside a relative index"), false;
        for (const uint32_t slot : p.relativeConstants) {
            if (!reflection) return SetErr(err, "no reflection data"), false;
            for (const auto& v : vars)
                if (v.slot == slot && v.used && (refused(v) || camera(v) || object(v)))
                    return SetErr(err, "relatively indexed constants with " + v.name), false;
        }
        for (const Operand& o : ops) {
            if (o.type != kOperandConstantBuffer || !o.immIndex2 || Find(o.index2[0], o.index2[1]) >= 0) continue;
            if (!reflection) return SetErr(err, "no reflection data"), false;
            const uint32_t slot = o.index2[0], reg = o.index2[1];
            for (const auto& v : vars) {
                if (v.slot != slot || v.start / 16 > reg || (v.start + v.size - 1) / 16 < reg) continue;
                if (refused(v) && v.used) return SetErr(err, "reads " + v.name), false;
                const CameraField* f = camera(v);
                const bool matrix = object(v);
                if (!f && !matrix) continue;
                if (v.start % 16 || v.columnMajor || v.size != (f ? f->size : 64u))
                    return SetErr(err, "unexpected layout of " + v.name), false;
                if (matrix && !opt.object) return SetErr(err, "reads " + v.name), false;
                const uint32_t row = reg - v.start / 16;
                if (f)
                    regs_.push_back({Kind::Camera, slot, reg, f->row + row, f->size == 12 ? 0x7u : 0xFu});
                else
                    regs_.push_back({v.name == "worldView" ? Kind::View : Kind::Clip, slot, reg, row, 0xF});
                break;
            }
        }
    }
    return true;
}

void EyeConstants::Prologue(uint32_t firstTemp, uint32_t eyeTemp, std::vector<uint32_t>& out) {
    firstTemp_ = firstTemp;
    auto add = [&](std::initializer_list<uint32_t> t) { out.insert(out.end(), t); };
    bool matrices = false;
    for (size_t i = 0; i < regs_.size(); ++i) {
        const Reg& r = regs_[i];
        const uint32_t t = firstTemp + static_cast<uint32_t>(i);
        // mov t, cb[slot][reg]; camera: movc t.<mask>, eye.xxxx, cb[patch][row], t
        add({kOpMov | (6u << 24), Dst(kOperandTemp, 0xF), t, kSrcCbXyzw, r.slot, r.reg});
        if (r.kind == Kind::Camera)
            add({kOpMovc | (10u << 24), Dst(kOperandTemp, r.mask), t, Src(kOperandTemp, Swz(0, 0, 0, 0)), eyeTemp,
                 kSrcCbXyzw, opt_.cbSlot, opt_.cameraRow + r.row, Src(kOperandTemp, kXyzw), t});
        else
            matrices = true;
    }
    if (!matrices) return;
    add({kOpIf | kTestNonZero | (3u << 24), Select1(kOperandTemp, 0), eyeTemp});
    for (size_t i = 0; i < regs_.size(); ++i) {
        const Reg& r = regs_[i];
        if (r.kind == Kind::Camera) continue;
        const uint32_t t = firstTemp + static_cast<uint32_t>(i), row = r.kind == Kind::Clip ? opt_.clipRow : opt_.viewRow;
        for (uint32_t c = 0; c < (r.kind == Kind::Clip ? 4u : 3u); ++c)
            add({kOpDp4 | Precise(1u << c) | (9u << 24), Dst(kOperandTemp, 1u << c), t, kSrcCbXyzw, r.slot, r.reg,
                 kSrcCbXyzw, opt_.cbSlot, row + c});
        if (r.kind == Kind::Clip && r.row == 3)
            add({kOpAdd | Precise(0xF) | (8u << 24), Dst(kOperandTemp, 0xF), t, Src(kOperandTemp, kXyzw), t, kSrcCbXyzw,
                 opt_.cbSlot, opt_.clipOffsetRow});
    }
    add({kOpEndIf | (1u << 24)});
}

bool EyeConstants::Rewrite(std::vector<uint32_t>& ins, std::string* err) const {
    std::vector<Operand> ops;
    OperandParser p;
    if (!ParseInstruction(ins, ops, p)) return SetErr(err, "cannot parse an instruction"), false;
    bool changed = false;
    for (size_t i = ops.size(); i-- > 0;) {  // from the last one back, so the earlier positions hold
        const Operand& o = ops[i];
        if (o.type != kOperandConstantBuffer || !o.immIndex2) continue;
        const int e = Find(o.index2[0], o.index2[1]);
        if (e < 0) continue;
        // cb#[#] -> r#: the index tokens are the operand's last two; swizzle and modifiers stay.
        uint32_t tok = ins[o.at];
        tok &= ~((0xFFu << 12) | (3u << 20) | (0x1FFu << 22));
        tok |= (kOperandTemp << 12) | (1u << 20);
        ins[o.at] = tok;
        ins[o.at + o.len - 2] = firstTemp_ + static_cast<uint32_t>(e);
        ins.erase(ins.begin() + static_cast<ptrdiff_t>(o.at + o.len - 1));
        changed = true;
    }
    if (changed) ins[0] = (ins[0] & ~(0x7Fu << 24)) | (static_cast<uint32_t>(ins.size()) << 24);
    return true;
}

}  // namespace qvfr::dxbc
