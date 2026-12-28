#include "mvr_ps_patch.h"

#include <algorithm>
#include <cstring>

#include "dxbc.h"
#include "mvr_eyes.h"
#include "tokens.h"

namespace qvfr::dxbc {

using namespace tokens;

namespace {

uint32_t Get32(const uint8_t* p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

void SetErr(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

enum class TexUse { None, Keep, Texel, Uv, Unsupported };

TexUse UseOf(uint32_t op) {
    switch (op) {
        case kOpLd:
        case kOpLdMs: return TexUse::Texel;
        case kOpResinfo:
        case kOpSampleInfo:
        case kOpSamplePos:
        case kOpBufInfo: return TexUse::Keep;
        case kOpSampleD: return TexUse::Unsupported;  // the gradients would need the scale too
        case kOpLod:
        case kOpGather4:
        case kOpGather4C:
        case kOpGather4Po:
        case kOpGather4PoC: return TexUse::Uv;
        default: return op >= kOpSample && op <= kOpSampleB ? TexUse::Uv : TexUse::Unsupported;
    }
}

// Texture registers of the screen textures, by name from the reflection chunk: reg -> index into the option list.
bool ScreenTextureRegs(std::vector<Chunk>& chunks, const MvrPsPatchOptions& opt, std::vector<std::pair<uint32_t, uint32_t>>& out,
                       std::string* err) {
    out.clear();
    const Chunk* rdef = Find(chunks, FourCC('R', 'D', 'E', 'F'));
    if (!rdef) return true;  // stripped: screen inputs only
    const auto& d = rdef->data;
    if (d.size() < 28) return SetErr(err, "reflection chunk too small"), false;
    const uint32_t bindCount = Get32(d.data() + 8), bindOffset = Get32(d.data() + 12), target = Get32(d.data() + 16);
    const uint32_t major = (target >> 4) & 0xF, minor = target & 0xF;
    const size_t stride = major == 5 && minor >= 1 ? 40 : 32;
    if (bindOffset + stride * bindCount > d.size()) return SetErr(err, "reflection bindings out of range"), false;
    for (uint32_t i = 0; i < bindCount; ++i) {
        const uint8_t* b = d.data() + bindOffset + stride * i;
        const uint32_t nameOff = Get32(b), type = Get32(b + 4), point = Get32(b + 20), count = Get32(b + 24);
        if (type != kSitTexture || nameOff >= d.size()) continue;
        const auto* s = reinterpret_cast<const char*>(d.data() + nameOff);
        const std::string name(s, strnlen(s, d.size() - nameOff));
        for (uint32_t k = 0; k < opt.screenTextures.size(); ++k) {
            if (name != opt.screenTextures[k]) continue;
            if (count != 1) return SetErr(err, "screen texture " + name + " is an array"), false;
            out.emplace_back(point, k);
        }
    }
    return true;
}

// B20 K4: the screen constants (cbuffer variables by name, float4 at a register start, used) as (constant buffer bind
// point, register, option index).
struct ScreenConst {
    uint32_t point, reg, k;
};
bool ScreenConstantRegs(std::vector<Chunk>& chunks, const MvrPsPatchOptions& opt, std::vector<ScreenConst>& out,
                        std::string* err) {
    out.clear();
    if (opt.screenConstants.empty()) return true;
    const Chunk* rdef = Find(chunks, FourCC('R', 'D', 'E', 'F'));
    if (!rdef) return true;  // stripped: none
    const auto& d = rdef->data;
    if (d.size() < 28) return SetErr(err, "reflection chunk too small"), false;
    const uint32_t cbCount = Get32(d.data()), cbOffset = Get32(d.data() + 4);
    const uint32_t bindCount = Get32(d.data() + 8), bindOffset = Get32(d.data() + 12), target = Get32(d.data() + 16);
    // The target is 0xFFFF0500 for ps_5_0: major in bits 8..15, minor in 0..7; SM5 variables have 40-byte entries.
    const uint32_t major = (target >> 8) & 0xFF, minor = target & 0xFF;
    const size_t bindStride = major == 5 && minor >= 1 ? 40 : 32, varStride = major >= 5 ? 40 : 24;
    if (bindOffset + bindStride * bindCount > d.size() || cbOffset + 24ull * cbCount > d.size())
        return SetErr(err, "reflection out of range"), false;
    auto name = [&](uint32_t off) {
        if (off >= d.size()) return std::string();
        const auto* s = reinterpret_cast<const char*>(d.data() + off);
        return std::string(s, strnlen(s, d.size() - off));
    };
    for (uint32_t c = 0; c < cbCount; ++c) {
        const uint8_t* cb = d.data() + cbOffset + 24 * c;
        const uint32_t varCount = Get32(cb + 4), varOffset = Get32(cb + 8), cbType = Get32(cb + 20);
        if (cbType != 0) continue;  // D3D_CT_CBUFFER only
        const std::string cbName = name(Get32(cb));
        uint32_t point = ~0u;
        for (uint32_t i = 0; i < bindCount; ++i) {
            const uint8_t* b = d.data() + bindOffset + bindStride * i;
            if (Get32(b + 4) == 0 /* D3D_SIT_CBUFFER */ && name(Get32(b)) == cbName) point = Get32(b + 20);
        }
        if (point == ~0u || varOffset + varStride * varCount > d.size()) continue;
        for (uint32_t v = 0; v < varCount; ++v) {
            const uint8_t* var = d.data() + varOffset + varStride * v;
            const uint32_t start = Get32(var + 4), size = Get32(var + 8), flags = Get32(var + 12);
            if (!(flags & 2) /* D3D_SVF_USED */ || start % 16 || size != 16) continue;
            const std::string varName = name(Get32(var));
            for (uint32_t k = 0; k < opt.screenConstants.size() && kMvrPsConstRow + k < kMvrPsRows; ++k)
                if (varName == opt.screenConstants[k].name) out.push_back({point, start / 16, k});
        }
    }
    return true;
}

}  // namespace

MvrPsPatchResult PatchPsForMvr(const void* code, size_t size, const MvrPsPatchOptions& opt, std::vector<uint8_t>& out,
                               MvrPsPatchInfo* info, std::string* err) {
    using R = MvrPsPatchResult;
    auto refuse = [&](const std::string& msg) {
        SetErr(err, msg);
        return R::Refused;
    };
    if (opt.cbSlot > 13) return refuse("cbSlot must be 0..13");
    if (opt.eyes && opt.viewInput == opt.pairs) return refuse("eyes takes the view number from the vertex shader, with pairs from the slice");
    if (opt.pairs && !opt.eyes) return refuse("pairs takes eyes");
    const uint32_t extraViews = opt.eyes ? kEyeViews - 1 : 1;
    const uint32_t texCount = static_cast<uint32_t>(opt.screenTextures.size());
    if (texCount > 32 || opt.texBase + texCount * extraViews > 128) return refuse("bad screen texture slots");
    std::vector<Chunk> chunks;
    if (!Parse(code, size, chunks, err)) return R::Refused;
    Chunk* shex = Find(chunks, FourCC('S', 'H', 'E', 'X'));
    if (!shex) shex = Find(chunks, FourCC('S', 'H', 'D', 'R'));
    Chunk* isgn = Find(chunks, FourCC('I', 'S', 'G', 'N'));
    if (!shex) return refuse("no SHEX/SHDR chunk");
    if (shex->data.size() % 4 || shex->data.size() < 8) return refuse("bad program chunk size");
    std::vector<uint32_t> in(shex->data.size() / 4);
    memcpy(in.data(), shex->data.data(), shex->data.size());
    if ((in[0] >> 16) != kPixelShader) return refuse("not a pixel shader");
    if (((in[0] >> 4) & 0xF) == 5 && (in[0] & 0xF) >= 1) return refuse("shader model 5.1 is not supported");
    if (in[1] != in.size()) return refuse("program length does not match the chunk");

    std::vector<std::pair<uint32_t, uint32_t>> texRegs;  // screen texture register -> option index
    if (!ScreenTextureRegs(chunks, opt, texRegs, err)) return R::Refused;
    auto texIndex = [&](uint32_t reg) -> int {
        for (const auto& [r, k] : texRegs)
            if (r == reg) return static_cast<int>(k);
        return -1;
    };
    std::vector<ScreenConst> consts;  // B20 K4
    if (!ScreenConstantRegs(chunks, opt, consts, err)) return R::Refused;
    uint32_t constsDynamic = 0;
    // The entry of `consts` an operand reads (-1: none).
    auto constIndex = [&](const Operand& o) -> int {
        if (o.type != kOperandConstantBuffer || !o.immIndex2) return -1;
        for (size_t e = 0; e < consts.size(); ++e)
            if (consts[e].point == o.index2[0] && consts[e].reg == o.index2[1]) return static_cast<int>(e);
        return -1;
    };
    if (consts.size() > 16) consts.resize(16);

    // Pass 1: declarations.
    struct InputDecl {
        uint32_t reg, mask;
    };
    std::vector<InputDecl> inputDecls;
    std::vector<std::pair<size_t, uint32_t>> resourceDecls;  // position, register
    size_t lastCb = 0, lastInput = 0, firstOutput = 0, lastResource = 0, globalFlagsEnd = 2, tempsAt = 0, firstInstr = 0;
    uint32_t temps = 0;
    bool haveTemps = false;
    for (size_t pc = 2; pc < in.size();) {
        const uint32_t op = Opcode(in[pc]);
        const uint32_t len = InstrLength(&in[pc], in.size() - pc);
        if (len == 0 || pc + len > in.size()) return refuse("bad instruction length");
        if (!IsDeclaration(op) && op != kOpCustomData) {
            firstInstr = pc;
            break;
        }
        if (op == kOpDclConstantBuffer) {
            if (len < 4) return refuse("bad constant buffer declaration");
            if (in[pc + 2] == opt.cbSlot) return refuse(kSlotUsed);
            if (in[pc] & 0x800) {  // dynamically indexed: a screen constant there could be read by index (left as is)
                const uint32_t point = in[pc + 2];
                const size_t before = consts.size();
                consts.erase(std::remove_if(consts.begin(), consts.end(),
                                            [&](const ScreenConst& c) { return c.point == point; }),
                             consts.end());
                constsDynamic += static_cast<uint32_t>(before - consts.size());
            }
            lastCb = pc + len;
        } else if (op == kOpDclInputPs || op == kOpDclInputPsSgv || op == kOpDclInputPsSiv) {
            if (len < 3 || ((in[pc + 1] >> 20) & 3) != 1) return refuse("unsupported input declaration");
            inputDecls.push_back({in[pc + 2], (in[pc + 1] >> 4) & 0xF});
            if (op == kOpDclInputPsSiv && len >= 4 && in[pc + 3] == kNameRenderTargetArrayIndex)
                return refuse("shader already reads SV_RenderTargetArrayIndex");
            lastInput = pc + len;
        } else if (op == kOpDclOutput || op == kOpDclOutputSiv || op == kOpDclOutput + 1) {
            if (!firstOutput) firstOutput = pc;
        } else if (op == kOpDclResource || op == kOpDclResourceRaw || op == kOpDclResourceStructured) {
            if (len < 3 || ((in[pc + 1] >> 20) & 3) != 1) return refuse("unsupported resource declaration");
            const uint32_t reg = in[pc + 2];
            if (reg >= opt.texBase && reg < opt.texBase + texCount * extraViews)
                return refuse(kTexSlotUsed);
            resourceDecls.emplace_back(pc, reg);
            lastResource = pc + len;
        } else if (op == kOpDclTemps) {
            haveTemps = true;
            tempsAt = pc;
            temps = in[pc + 1];
        } else if (op == kOpDclGlobalFlags) {
            globalFlagsEnd = pc + len;
        }
        pc += len;
    }
    if (!firstInstr) return refuse("no instructions");

    // A screen UV that comes divided from the vertex shader and is scaled here: mul dst, input, screenSpaceDimensions with x
    // and y of the constant alone. `axes`: for each written component of dst (2 bits each) which of the two it holds.
    const auto dividedUv = [&](uint32_t token, uint32_t op, const std::vector<Operand>& o, uint32_t& mask, uint32_t& axes) {
        if (op != kOpMul || o.size() != 3 || (token >> 13 & 1) /* saturate */ || o[0].type != kOperandTemp || !o[0].immIndex) return false;
        const int k = o[1].type == kOperandInput ? 2 : 1;
        const Operand &in1 = o[3 - k], &scale = o[k];
        const int e = constIndex(scale);
        if (((in1.token >> 2) & 3) != 1 || in1.type != kOperandInput || !in1.immIndex || e < 0 || opt.screenConstants[consts[e].k].name != "screenSpaceDimensions" ||
            (in1.token >> 31) || (scale.token >> 31) || ((scale.token >> 2) & 3) != 1)
            return false;
        mask = (o[0].token >> 4) & 0xF;
        axes = (scale.token >> 4) & 0xFF;
        for (uint32_t c = 0; c < 4; ++c)
            if ((mask >> c & 1) && ((axes >> (2 * c)) & 3) > 1) return false;
        return mask != 0;
    };

    // Pass 2: screen inputs (divided by their own w) and screen texture reads.
    uint32_t screenMask = 0, texMask = 0, wraps = 0, constMask = 0;
    bool relativeInput = false;
    std::vector<uint32_t> evalInputs;
    std::vector<Operand> ops;
    for (size_t pc = firstInstr; pc < in.size();) {
        const uint32_t op = Opcode(in[pc]);
        const uint32_t len = InstrLength(&in[pc], in.size() - pc);
        if (len == 0 || pc + len > in.size()) return refuse("bad instruction length");
        if (op == kOpCustomData || IsDeclaration(op)) {
            pc += len;
            continue;
        }
        if (op == kOpInterfaceCall) return refuse("interface calls are not supported");
        const std::vector<uint32_t> ins(in.begin() + pc, in.begin() + pc + len);
        OperandParser p;
        if (!ParseInstruction(ins, ops, p))
            return refuse("cannot parse the operands of opcode " + std::to_string(op) + " at token " + std::to_string(pc));
        relativeInput = relativeInput || p.relativeInput;
        if (op >= kOpEvalSnapped && op <= kOpEvalCentroid)
            for (const auto& o : ops)
                if (o.type == kOperandInput && o.immIndex) evalInputs.push_back(o.index);
        if (op == kOpDiv && ops.size() == 3) {
            const Operand &a = ops[1], &b = ops[2];
            const bool swzA = (a.token & 3) == 2 && ((a.token >> 2) & 3) == 1;
            const bool swzB = (b.token & 3) == 2 && ((b.token >> 2) & 3) == 1;
            const uint32_t selA = (a.token >> 4) & 0xFF, selB = (b.token >> 4) & 0xFF;
            bool aXy = swzA;
            for (int c = 0; c < 4; ++c) aXy = aXy && ((selA >> (2 * c)) & 3) <= 1;
            if (a.type == kOperandInput && b.type == kOperandInput && a.immIndex && b.immIndex && a.index == b.index &&
                a.index < 32 && aXy && swzB && selB == 0xFF && (a.token >> 31) == 0 && (b.token >> 31) == 0)
                screenMask |= 1u << a.index;
        }
        for (const auto& o : ops)
            if (const int k = constIndex(o); k >= 0) constMask |= 1u << k;
        for (const auto& o : ops) {
            if (o.type != kOperandResource || !o.immIndex) continue;
            const int k = texIndex(o.index);
            if (k < 0) continue;
            const TexUse use = UseOf(op);
            if (use == TexUse::Unsupported)
                return refuse("opcode " + std::to_string(op) + " reads a screen texture");
            if (use != TexUse::Keep) {
                texMask |= 1u << k;
                ++wraps;
            }
        }
        pc += len;
    }
    // Screen inputs need x, y and w declared.
    for (uint32_t r = 0; r < 32; ++r) {
        if (!(screenMask & (1u << r))) continue;
        bool ok = false;
        for (const auto& d : inputDecls)
            if (d.reg == r && (d.mask & 0xB) == 0xB) ok = true;
        if (!ok) screenMask &= ~(1u << r);
    }
    EyeConstants eyes;
    if (opt.eyes) {
        EyeConstants::Options eo;
        eo.cbSlot = opt.cbSlot;
        eo.cameraRow = kMvrPsEyesCameraRow;
        if (!eyes.Scan(chunks, in, firstInstr, eo, err)) return R::Refused;
        MvrPsPatchOptions own;
        own.screenTextures = kEyeRefusedTextures;
        std::vector<std::pair<uint32_t, uint32_t>> found;
        if (!ScreenTextureRegs(chunks, own, found, err)) return R::Refused;
        for (const auto& [slot, k] : found)  // one the caller has a texture of every view for is a screen texture
            if (std::find(opt.screenTextures.begin(), opt.screenTextures.end(), kEyeRefusedTextures[k]) == opt.screenTextures.end())
                return refuse("reads " + kEyeRefusedTextures[k]);
    }
    if (!screenMask && !texMask && !eyes.Count() && !(opt.eyes && constMask)) return R::NotNeeded;
    if (screenMask && relativeInput) return refuse("relatively indexed inputs");
    for (uint32_t r : evalInputs)
        if (r < 32 && (screenMask & (1u << r))) return refuse("eval_* on a screen input");
    if (!isgn) return refuse("no ISGN chunk (ISG1 not supported)");

    // Input signature: SV_RenderTargetArrayIndex after the last input register.
    std::vector<SigElement> sig;
    if (!ReadSignature(*isgn, sig, err)) return R::Refused;
    uint32_t maxReg = 0;
    bool anyInput = false;
    for (const auto& e : sig) {
        maxReg = std::max(maxReg, e.reg);
        anyInput = true;
    }
    for (const auto& d : inputDecls) {
        maxReg = std::max(maxReg, d.reg);
        anyInput = true;
    }
    MvrPsPatchInfo inf;
    inf.viewReg = opt.viewInput ? kViewReg : opt.pairs ? kSliceReg : opt.viewReg ? opt.viewReg : (anyInput ? maxReg + 1 : 0);
    if (inf.viewReg >= 32) return refuse("no free input register");
    for (const auto& e : sig)
        if (e.reg == inf.viewReg) return refuse("input register for the view number already used");
    {
        SigElement e;
        e.name = opt.viewInput ? kViewSemantic : "SV_RenderTargetArrayIndex";
        e.systemValue = opt.viewInput ? 0 : kNameRenderTargetArrayIndex;
        e.componentType = kTypeUint32;
        e.reg = inf.viewReg;
        e.mask = 0x1;
        e.rwMask = 0x1;
        sig.push_back(e);
    }

    // Temps: S and O, the scaled coordinate, the gated view number, one per screen input.
    inf.firstTemp = temps;
    const uint32_t tSo = temps, tUv = temps + 1, tView = temps + 2;
    uint32_t screenTemp[32] = {};
    uint32_t next = temps + 3;
    for (uint32_t r = 0; r < 32; ++r)
        if (screenMask & (1u << r)) {
            screenTemp[r] = next++;
            ++inf.screenInputs;
        }
    uint32_t constTemp[16] = {};  // B20 K4: per used entry of `consts`
    for (size_t e = 0; e < consts.size(); ++e)
        if (constMask & (1u << e)) {
            constTemp[e] = next++;
            inf.constantMask |= 1u << consts[e].k;
        }
    inf.constantsDynamic = constsDynamic;
    const uint32_t eyeTemp = next;  // with eyes: whether it is the right eye, then the eye's constants
    if (eyes.Count()) next += 1 + eyes.Count();
    inf.eyeConstants = eyes.Count();
    inf.temps = next - temps;
    inf.screenInputMask = screenMask;
    inf.textureMask = texMask;
    inf.textureRegs.assign(opt.screenTextures.size(), MvrPsPatchInfo::kNoRegister);
    for (const auto& [r, k] : texRegs)
        if (texMask & (1u << k)) inf.textureRegs[k] = r;

    // New declarations.
    const uint32_t cbDecl[4] = {kOpDclConstantBuffer | (opt.eyes ? kDynamicIndexed : 0u) | (4u << 24), kSrcCbXyzw, opt.cbSlot,
                                opt.eyes ? kMvrPsEyesRows : kMvrPsRows};
    // dcl_input_ps_siv constant v#.x, rendertarget_array_index; with viewInput dcl_input_ps constant v#.x
    std::vector<uint32_t> viewDecl = {kOpDclInputPsSiv | (kInterpolationConstant << 11) | (4u << 24),
                                      Dst(kOperandInput, 0x1), inf.viewReg, kNameRenderTargetArrayIndex};
    if (opt.viewInput)
        viewDecl = {kOpDclInputPs | (kInterpolationConstant << 11) | (3u << 24), Dst(kOperandInput, 0x1), inf.viewReg};
    std::vector<uint32_t> texDecls;
    for (uint32_t k = 0; k < opt.screenTextures.size(); ++k) {
        if (!(texMask & (1u << k))) continue;
        for (const auto& [r, idx] : texRegs) {
            if (idx != k) continue;
            for (const auto& [at, reg] : resourceDecls) {
                if (reg != r) continue;
                const uint32_t len = InstrLength(&in[at], in.size() - at);
                std::vector<uint32_t> d(in.begin() + at, in.begin() + at + len);
                for (uint32_t v = 0; v < extraViews; ++v) {
                    d[2] = opt.texBase + v * texCount + k;
                    texDecls.insert(texDecls.end(), d.begin(), d.end());
                }
                break;
            }
            break;
        }
    }
    const size_t viewInsert = lastInput ? lastInput : firstOutput ? firstOutput : firstInstr;
    const size_t cbInsert = lastCb ? lastCb : globalFlagsEnd;
    const size_t texInsert = lastResource ? lastResource : cbInsert;

    // Prologue: the gated view number (ieq on row 2.x, and with SV_RenderTargetArrayIndex), movc S/O by it, then
    // each screen input into its temp.
    std::vector<uint32_t> prologue = {kOpIeq | (8u << 24), Dst(kOperandTemp, 0x1), tView,
                                      kSrcCbX, opt.cbSlot, 2,
                                      kSrcImm1, kMvrPsMagic,
                                      kOpAnd | (7u << 24), Dst(kOperandTemp, 0x1), tView,
                                      Select1(kOperandTemp, 0), tView,
                                      Select1(kOperandInput, 0), inf.viewReg,
                                      kOpMovc | (13u << 24), Dst(kOperandTemp, 0xF), tSo,
                                      Src(kOperandTemp, Swz(0, 0, 0, 0)), tView,
                                      kSrcCbXyzw, opt.cbSlot, 0,
                                      kSrcImm4, kFloatOne, kFloatOne, 0, 0};
    // Appends row k of the view's rows: with eyes cb[slot][view.w + k], view.w = 4 * the view number.
    auto addViewRow = [&](std::vector<uint32_t>& t, uint32_t k) {
        if (opt.eyes)
            t.insert(t.end(), {kSrcCbRelXyzw, opt.cbSlot, k, Select1(kOperandTemp, 3), tView});
        else
            t.insert(t.end(), {kSrcCbXyzw, opt.cbSlot, k < 2 ? k : kMvrPsConstRow + k - 2});
    };
    auto setLength = [](std::vector<uint32_t>& t) { t[0] |= static_cast<uint32_t>(t.size()) << 24; };
    if (opt.eyes) {
        // ieq g.y, cb[K].x, l(magic); and g.x, view.x, g.y; and g.x, g.x, l(3); ieq g.yz, g.xx, l(1, 2); ishl g.w, g.x, l(2);
        // movc so, g.xxxx, the view's row 0, l(1, 1, 0, 0)
        prologue = {kOpIeq | (8u << 24), Dst(kOperandTemp, 0x2), tView, kSrcCbX, opt.cbSlot, kMvrPsEyesKeyRow, kSrcImm1, kMvrPsMagic,
                    kOpAnd | (7u << 24), Dst(kOperandTemp, 0x1), tView, Select1(kOperandInput, 0), inf.viewReg,
                    Select1(kOperandTemp, 1), tView,
                    kOpAnd | (7u << 24), Dst(kOperandTemp, 0x1), tView, Select1(kOperandTemp, 0), tView, kSrcImm1, kEyeViews - 1,
                    kOpIeq | (10u << 24), Dst(kOperandTemp, 0x6), tView, Src(kOperandTemp, Swz(0, 0, 0, 0)), tView, kSrcImm4, 0, 1, 2, 0,
                    kOpIshl | (7u << 24), Dst(kOperandTemp, 0x8), tView, Select1(kOperandTemp, 0), tView, kSrcImm1, 2};
        if (opt.pairs) {
            // The slice's two bits change places: ushr g.z, g.x, l(1); and g.x, g.x, l(1); ishl g.x, g.x, l(1);
            // iadd g.x, g.x, g.z, after the third instruction above.
            const std::vector<uint32_t> swap = {kOpUshr | (7u << 24), Dst(kOperandTemp, 0x4), tView, Select1(kOperandTemp, 0), tView, kSrcImm1, 1,
                                                kOpAnd | (7u << 24), Dst(kOperandTemp, 0x1), tView, Select1(kOperandTemp, 0), tView, kSrcImm1, 1,
                                                kOpIshl | (7u << 24), Dst(kOperandTemp, 0x1), tView, Select1(kOperandTemp, 0), tView, kSrcImm1, 1,
                                                kOpIadd | (7u << 24), Dst(kOperandTemp, 0x1), tView, Select1(kOperandTemp, 0), tView, Select1(kOperandTemp, 2), tView};
            prologue.insert(prologue.begin() + 8 + 7 + 7, swap.begin(), swap.end());
        }
        std::vector<uint32_t> so = {kOpMovc, Dst(kOperandTemp, 0xF), tSo, Src(kOperandTemp, Swz(0, 0, 0, 0)), tView};
        addViewRow(so, 0);
        so.insert(so.end(), {kSrcImm4, kFloatOne, kFloatOne, 0, 0});
        setLength(so);
        prologue.insert(prologue.end(), so.begin(), so.end());
        if (eyes.Count()) {  // and e.x, g.x, l(1)
            prologue.insert(prologue.end(), {kOpAnd | (7u << 24), Dst(kOperandTemp, 0x1), eyeTemp, Select1(kOperandTemp, 0),
                                             tView, kSrcImm1, 1});
            eyes.Prologue(eyeTemp + 1, eyeTemp, prologue);
        }
    }
    // B20 K4: each screen constant read into its temp, its masked components from row kMvrPsConstRow + k in the extra
    // view: mov t, cbP[reg]; movc t.<mask>, view.xxxx, cb[slot][row], t
    for (size_t e = 0; e < consts.size(); ++e) {
        if (!(constMask & (1u << e))) continue;
        const uint32_t t = constTemp[e];
        prologue.insert(prologue.end(), {kOpMov | (6u << 24), Dst(kOperandTemp, 0xF), t, kSrcCbXyzw, consts[e].point,
                                         consts[e].reg});
        std::vector<uint32_t> movc = {kOpMovc, Dst(kOperandTemp, opt.screenConstants[consts[e].k].mask & 0xF), t,
                                      Src(kOperandTemp, Swz(0, 0, 0, 0)), tView};
        addViewRow(movc, 2 + consts[e].k);
        movc.insert(movc.end(), {Src(kOperandTemp, kXyzw), t});
        setLength(movc);
        prologue.insert(prologue.end(), movc.begin(), movc.end());
    }
    for (uint32_t r = 0; r < 32; ++r) {
        if (!(screenMask & (1u << r))) continue;
        const uint32_t t = screenTemp[r];
        // mul t.xy, v.wwww, so.zwzz; mad t.xy, v.xyxx, so.xyxx, t.xyxx
        prologue.insert(prologue.end(), {kOpMul | (7u << 24), Dst(kOperandTemp, 0x3), t, Src(kOperandInput, 0xFF), r,
                                         Src(kOperandTemp, Swz(2, 3, 2, 2)), tSo});
        prologue.insert(prologue.end(), {kOpMad | (9u << 24), Dst(kOperandTemp, 0x3), t,
                                         Src(kOperandInput, Swz(0, 1, 0, 0)), r, Src(kOperandTemp, Swz(0, 1, 0, 0)), tSo,
                                         Src(kOperandTemp, Swz(0, 1, 0, 0)), t});
        uint32_t declMask = 0;
        for (const auto& d : inputDecls)
            if (d.reg == r) declMask |= d.mask;
        if (declMask & 0xC)
            prologue.insert(prologue.end(),
                            {kOpMov | (5u << 24), Dst(kOperandTemp, declMask & 0xC), t, Src(kOperandInput, kXyzw), r});
    }

    // Pass 3: copy with the insertions and rewrites.
    std::vector<uint32_t> res(in.begin(), in.begin() + 2);
    for (size_t pc = 2; pc < in.size();) {
        if (pc == cbInsert) res.insert(res.end(), cbDecl, cbDecl + 4);
        if (pc == texInsert) res.insert(res.end(), texDecls.begin(), texDecls.end());
        if (pc == viewInsert) res.insert(res.end(), viewDecl.begin(), viewDecl.end());
        if (pc == firstInstr) {
            if (!haveTemps) res.insert(res.end(), {kOpDclTemps | (2u << 24), inf.temps});
            res.insert(res.end(), prologue.begin(), prologue.end());
        }
        const uint32_t op = Opcode(in[pc]);
        const uint32_t len = InstrLength(&in[pc], in.size() - pc);
        std::vector<uint32_t> ins(in.begin() + pc, in.begin() + pc + len);
        pc += len;
        if (op == kOpCustomData || IsDeclaration(op)) {
            if (op == kOpDclTemps && haveTemps) ins[1] += inf.temps;
            res.insert(res.end(), ins.begin(), ins.end());
            continue;
        }
        OperandParser p;
        if (!ParseInstruction(ins, ops, p)) return refuse("cannot parse an instruction");
        uint32_t uvMask = 0, uvAxes = 0, uvTemp = 0;
        const bool divided = texMask && dividedUv(ins[0], op, ops, uvMask, uvAxes);
        if (divided) {
            uvTemp = ops[0].index;
            const Operand& v = ops[ops[1].type == kOperandInput ? 1 : 2];
            MvrPsPatchInfo::DividedInput d{v.index, 4, 4};
            for (uint32_t c = 0; c < 4; ++c)
                if (uvMask >> c & 1) ((uvAxes >> (2 * c) & 3) ? d.y : d.x) = (v.token >> (4 + 2 * c)) & 3;
            inf.dividedInputs.push_back(d);
        }
        for (const auto& [tokAt, idxAt] : p.inputs) {
            const uint32_t r = ins[idxAt];
            if (r >= 32 || !(screenMask & (1u << r))) continue;
            ins[tokAt] = (ins[tokAt] & ~(0xFFu << 12)) | (kOperandTemp << 12);
            ins[idxAt] = screenTemp[r];
        }
        // B20 K4: a read of a screen constant becomes a read of its temp (cb#[#] -> r#, modifiers kept); from the last
        // operand back, so the earlier positions hold, then parsed again for the rewrites below.
        bool constRewritten = false;
        for (size_t i = ops.size(); i-- > 0;) {
            const int e = constIndex(ops[i]);
            if (e < 0 || !(constMask & (1u << e))) continue;
            const Operand& o = ops[i];
            size_t ext = 0;
            for (bool more = (ins[o.at] >> 31) != 0; more; ++ext) more = (ins[o.at + 1 + ext] >> 31) != 0;
            uint32_t tok = ins[o.at];
            tok &= ~((0xFFu << 12) | (3u << 20) | (0x1FFu << 22));
            tok |= (kOperandTemp << 12) | (1u << 20);
            std::vector<uint32_t> repl = {tok};
            repl.insert(repl.end(), ins.begin() + o.at + 1, ins.begin() + o.at + 1 + ext);
            repl.push_back(constTemp[e]);
            ins.erase(ins.begin() + o.at, ins.begin() + o.at + o.len);
            ins.insert(ins.begin() + o.at, repl.begin(), repl.end());
            ++inf.constantReads;
            constRewritten = true;
        }
        if (constRewritten) {
            if (ins.size() > 127) return refuse("instruction too long");
            ins[0] = (ins[0] & ~(0x7Fu << 24)) | (static_cast<uint32_t>(ins.size()) << 24);
            OperandParser p2;
            if (!ParseInstruction(ins, ops, p2)) return refuse("cannot parse a rewritten instruction");
        }
        if (eyes.Count()) {
            if (!eyes.Rewrite(ins, err)) return R::Refused;
            OperandParser p3;
            if (!ParseInstruction(ins, ops, p3)) return refuse("cannot parse a rewritten instruction");
        }
        int tex = -1;
        size_t texOp = 0;
        for (size_t i = 0; i < ops.size(); ++i)
            if (ops[i].type == kOperandResource && ops[i].immIndex && texIndex(ops[i].index) >= 0) {
                tex = texIndex(ops[i].index);
                texOp = i;
            }
        const TexUse use = tex >= 0 ? UseOf(op) : TexUse::None;
        if (use != TexUse::Texel && use != TexUse::Uv) {
            res.insert(res.end(), ins.begin(), ins.end());
            if (divided) {  // mad dst, dst, so.<axis>, so.<axis + 2>
                res.insert(res.end(), {kOpMad | (9u << 24), Dst(kOperandTemp, uvMask), uvTemp, Src(kOperandTemp, kXyzw), uvTemp,
                                       Src(kOperandTemp, uvAxes), tSo, Src(kOperandTemp, uvAxes | 0xAA), tSo});
            }
            continue;
        }
        // if_nz view; [mul uv, coord, cb[1]]; the instruction on the extra view's texture; else; as it was; endif
        std::vector<uint32_t> alt = ins;
        alt[ops[texOp].indexAt] = opt.texBase + static_cast<uint32_t>(tex);
        res.insert(res.end(), {kOpIf | kTestNonZero | (3u << 24), Select1(kOperandTemp, 0), tView});
        if (use == TexUse::Uv && !(opt.unscaled >> tex & 1)) {
            if (ops.size() < 2) return refuse("sample without coordinates");
            const Operand& c = ops[1];
            std::vector<uint32_t> mul = {kOpMul, Dst(kOperandTemp, 0xF), tUv};
            mul.insert(mul.end(), ins.begin() + c.at, ins.begin() + c.at + c.len);
            addViewRow(mul, 1);
            if (mul.size() > 127) return refuse("instruction too long");
            mul[0] |= static_cast<uint32_t>(mul.size()) << 24;
            res.insert(res.end(), mul.begin(), mul.end());
            std::vector<uint32_t> a(alt.begin(), alt.begin() + c.at);
            a.insert(a.end(), {Src(kOperandTemp, kXyzw), tUv});
            a.insert(a.end(), alt.begin() + c.at + c.len, alt.end());
            if (a.size() > 127) return refuse("instruction too long");
            a[0] = (a[0] & ~(0x7Fu << 24)) | (static_cast<uint32_t>(a.size()) << 24);
            alt = std::move(a);
            ++inf.scaled;
        }
        if (opt.eyes) {
            // if_nz view == 1; its texture; else; if_nz view == 2; its texture; else; view 3's; endif; endif
            OperandParser p4;
            if (!ParseInstruction(alt, ops, p4)) return refuse("cannot parse a rewritten instruction");
            size_t at = 0;
            for (const Operand& o : ops)
                if (o.type == kOperandResource) at = o.indexAt;
            for (uint32_t v = 1; v <= extraViews; ++v) {
                if (v < extraViews) res.insert(res.end(), {kOpIf | kTestNonZero | (3u << 24), Select1(kOperandTemp, v), tView});
                alt[at] = opt.texBase + (v - 1) * texCount + static_cast<uint32_t>(tex);
                res.insert(res.end(), alt.begin(), alt.end());
                if (v < extraViews) res.push_back(kOpElse | (1u << 24));
            }
            res.insert(res.end(), extraViews - 1, kOpEndIf | (1u << 24));
        } else {
            res.insert(res.end(), alt.begin(), alt.end());
        }
        res.push_back(kOpElse | (1u << 24));
        res.insert(res.end(), ins.begin(), ins.end());
        res.push_back(kOpEndIf | (1u << 24));
        ++inf.wrapped;
    }
    res[1] = static_cast<uint32_t>(res.size());

    shex->data.resize(res.size() * 4);
    memcpy(shex->data.data(), res.data(), shex->data.size());
    *isgn = WriteSignature(isgn->fourcc, sig);
    out = Build(chunks);
    if (info) *info = inf;
    return R::Patched;
}

bool ViewFromVertexShader(const void* code, size_t size, std::vector<uint8_t>& out, std::string* err) {
    std::vector<Chunk> chunks;
    if (!Parse(code, size, chunks, err)) return false;
    Chunk* shex = Find(chunks, FourCC('S', 'H', 'E', 'X'));
    Chunk* isgn = Find(chunks, FourCC('I', 'S', 'G', 'N'));
    if (!shex || !isgn || shex->data.size() % 4 || shex->data.size() < 8) return SetErr(err, "no program or inputs"), false;
    std::vector<SigElement> sig;
    if (!ReadSignature(*isgn, sig, err)) return false;
    SigElement* view = nullptr;
    for (auto& e : sig) {
        if (e.reg == kViewReg) return SetErr(err, "input register for the view number already used"), false;
        if (e.systemValue == kNameRenderTargetArrayIndex) view = &e;
    }
    if (!view || view->mask != 1) return SetErr(err, "no SV_RenderTargetArrayIndex in a register's x"), false;
    const uint32_t from = view->reg;
    for (const auto& e : sig)
        if (&e != view && e.reg == from) return SetErr(err, "the view number shares its register"), false;
    view->name = kViewSemantic;
    view->semanticIndex = 0;
    view->systemValue = 0;
    view->reg = kViewReg;

    std::vector<uint32_t> in(shex->data.size() / 4), res;
    memcpy(in.data(), shex->data.data(), shex->data.size());
    res.assign(in.begin(), in.begin() + 2);
    std::vector<Operand> ops;
    for (size_t pc = 2; pc < in.size();) {
        const uint32_t op = Opcode(in[pc]);
        const uint32_t len = InstrLength(&in[pc], in.size() - pc);
        if (len == 0 || pc + len > in.size()) return SetErr(err, "bad instruction length"), false;
        std::vector<uint32_t> ins(in.begin() + pc, in.begin() + pc + len);
        pc += len;
        if (op == kOpDclInputPsSiv && len >= 4 && ins[2] == from) {  // dcl_input_ps constant v31.x
            ins = {kOpDclInputPs | (kInterpolationConstant << 11) | (3u << 24), Dst(kOperandInput, 0x1), kViewReg};
        } else if (op != kOpCustomData && !IsDeclaration(op)) {
            OperandParser p;
            if (!ParseInstruction(ins, ops, p) || p.relativeInput)
                return SetErr(err, "cannot parse an instruction"), false;
            for (const auto& [tokAt, idxAt] : p.inputs)
                if (ins[idxAt] == from) ins[idxAt] = kViewReg;
        }
        res.insert(res.end(), ins.begin(), ins.end());
    }
    res[1] = static_cast<uint32_t>(res.size());
    shex->data.resize(res.size() * 4);
    memcpy(shex->data.data(), res.data(), shex->data.size());
    *isgn = WriteSignature(isgn->fourcc, sig);
    out = Build(chunks);
    return true;
}

MvrPsPatchResult PatchPsMsDims(const void* code, size_t size, uint32_t cbSlot, std::vector<uint8_t>& out,
                               MsDimsPatchInfo* info, std::string* err) {
    using R = MvrPsPatchResult;
    auto refuse = [&](const std::string& msg) {
        SetErr(err, msg);
        return R::Refused;
    };
    if (cbSlot > 13) return refuse("cbSlot must be 0..13");
    std::vector<Chunk> chunks;
    if (!Parse(code, size, chunks, err)) return R::Refused;
    Chunk* shex = Find(chunks, FourCC('S', 'H', 'E', 'X'));
    if (!shex) shex = Find(chunks, FourCC('S', 'H', 'D', 'R'));
    if (!shex) return refuse("no SHEX/SHDR chunk");
    if (shex->data.size() % 4 || shex->data.size() < 8) return refuse("bad program chunk size");
    std::vector<uint32_t> in(shex->data.size() / 4);
    memcpy(in.data(), shex->data.data(), shex->data.size());
    if ((in[0] >> 16) != kPixelShader) return refuse("not a pixel shader");
    if (((in[0] >> 4) & 0xF) == 5 && (in[0] & 0xF) >= 1) return refuse("shader model 5.1 is not supported");
    if (in[1] != in.size()) return refuse("program length does not match the chunk");

    // Pass 1: declarations (the multisampled textures, the constant buffers, the temps).
    constexpr uint32_t kDimTexture2DMS = 4, kDimTexture2DMSArray = 9;
    std::vector<uint32_t> msRegs;
    size_t lastCb = 0, globalFlagsEnd = 2, firstInstr = 0;
    uint32_t temps = 0;
    bool haveTemps = false;
    for (size_t pc = 2; pc < in.size();) {
        const uint32_t op = Opcode(in[pc]);
        const uint32_t len = InstrLength(&in[pc], in.size() - pc);
        if (len == 0 || pc + len > in.size()) return refuse("bad instruction length");
        if (!IsDeclaration(op) && op != kOpCustomData) {
            firstInstr = pc;
            break;
        }
        if (op == kOpDclConstantBuffer) {
            if (len < 4) return refuse("bad constant buffer declaration");
            if (in[pc + 2] == cbSlot) return refuse(kSlotUsed);
            lastCb = pc + len;
        } else if (op == kOpDclResource) {
            const uint32_t dim = (in[pc] >> 11) & 0x1F;
            if ((dim == kDimTexture2DMS || dim == kDimTexture2DMSArray) && len >= 3 && ((in[pc + 1] >> 20) & 3) == 1)
                msRegs.push_back(in[pc + 2]);
        } else if (op == kOpDclTemps) {
            haveTemps = true;
            temps = in[pc + 1];
        } else if (op == kOpDclGlobalFlags) {
            globalFlagsEnd = pc + len;
        }
        pc += len;
    }
    if (!firstInstr) return refuse("no instructions");
    if (msRegs.empty()) return R::NotNeeded;
    auto isMs = [&](uint32_t reg) { return std::find(msRegs.begin(), msRegs.end(), reg) != msRegs.end(); };

    // The clamp of one resinfo (its operands), or an empty list: it stays as it is.
    MsDimsPatchInfo inf;
    const uint32_t tG = temps;
    constexpr uint32_t kRetFloat = 0, kRetUint = 2;
    auto clampFor = [&](const std::vector<uint32_t>& ins, const std::vector<Operand>& ops) {
        std::vector<uint32_t> c;
        if (ops.size() != 3) return c;
        const Operand &d = ops[0], &r = ops[2];
        const uint32_t ret = (ins[0] >> 11) & 3;
        const bool maskMode = (d.token & 3) == 2 && ((d.token >> 2) & 3) == 0;
        const bool swzMode = (r.token & 3) == 2 && ((r.token >> 2) & 3) == 1;
        if ((ret != kRetFloat && ret != kRetUint) || d.type != kOperandTemp || !d.immIndex || !maskMode || !swzMode ||
            (d.token >> 31) != 0)
            return c;
        const uint32_t mask = (d.token >> 4) & 0xF, swz = (r.token >> 4) & 0xFF;
        uint32_t cmask = 0, from = 0;  // the components that get the width (x) or height (y), from tG.y or tG.z
        for (uint32_t k = 0; k < 4; ++k) {
            const uint32_t sel = (swz >> (2 * k)) & 3;
            if (!(mask & (1u << k)) || sel > 1) continue;
            cmask |= 1u << k;
            from |= (sel + 1) << (2 * k);
        }
        if (!cmask) return c;
        // ieq tG.x, cb[slot][0].z, l(magic); movc tG.yz, tG.xxxx, cb[slot][0].xxyx, l(-1, -1, -1, -1)
        const uint32_t cbZ = 2u | (2u << 2) | (2u << 4) | (kOperandConstantBuffer << 12) | (2u << 20);
        const uint32_t cbXxyx = 2u | (1u << 2) | (Swz(0, 0, 1, 0) << 4) | (kOperandConstantBuffer << 12) | (2u << 20);
        c = {kOpIeq | (8u << 24), Dst(kOperandTemp, 0x1), tG, cbZ, cbSlot, 0, kSrcImm1, kMsDimsMagic,
             kOpMovc | (13u << 24), Dst(kOperandTemp, 0x6), tG, Src(kOperandTemp, Swz(0, 0, 0, 0)), tG, cbXxyx, cbSlot, 0,
             kSrcImm4, ~0u, ~0u, ~0u, ~0u};
        // The float return type: utof tG.yz, tG.xyzx (no clamp: 4294967296.0)
        if (ret == kRetFloat) c.insert(c.end(), {kOpUtof | (5u << 24), Dst(kOperandTemp, 0x6), tG, Src(kOperandTemp, kXyzw), tG});
        // umin (min) d.<cmask>, d.xyzw, tG.<from>
        c.insert(c.end(), {(ret == kRetUint ? kOpUmin : kOpMin) | (7u << 24), Dst(kOperandTemp, cmask), d.index,
                           Src(kOperandTemp, kXyzw), d.index, Src(kOperandTemp, from), tG});
        return c;
    };

    // Pass 2: copy with the clamps after each resinfo of a multisampled texture.
    std::vector<uint32_t> res(in.begin(), in.begin() + 2);
    const size_t cbInsert = lastCb ? lastCb : globalFlagsEnd;
    const uint32_t cbDecl[4] = {kOpDclConstantBuffer | (4u << 24), kSrcCbXyzw, cbSlot, 1};
    std::vector<Operand> ops;
    for (size_t pc = 2; pc < in.size();) {
        if (pc == cbInsert) res.insert(res.end(), cbDecl, cbDecl + 4);
        if (pc == firstInstr && !haveTemps) res.insert(res.end(), {kOpDclTemps | (2u << 24), 1});
        const uint32_t op = Opcode(in[pc]);
        const uint32_t len = InstrLength(&in[pc], in.size() - pc);
        if (len == 0 || pc + len > in.size()) return refuse("bad instruction length");
        std::vector<uint32_t> ins(in.begin() + pc, in.begin() + pc + len);
        pc += len;
        if (op == kOpDclTemps) ++ins[1];
        res.insert(res.end(), ins.begin(), ins.end());
        if (op != kOpResinfo) continue;
        OperandParser p;
        if (!ParseInstruction(ins, ops, p)) return refuse("cannot parse a resinfo");
        if (ops.size() != 3 || ops[2].type != kOperandResource || !ops[2].immIndex || !isMs(ops[2].index)) continue;
        const std::vector<uint32_t> c = clampFor(ins, ops);
        if (c.empty()) {
            ++inf.skipped;
            continue;
        }
        res.insert(res.end(), c.begin(), c.end());
        ++inf.clamped;
    }
    if (!inf.clamped) {
        if (info) *info = inf;
        return R::NotNeeded;
    }
    res[1] = static_cast<uint32_t>(res.size());
    shex->data.resize(res.size() * 4);
    memcpy(shex->data.data(), res.data(), shex->data.size());
    out = Build(chunks);
    if (info) *info = inf;
    return R::Patched;
}

}  // namespace qvfr::dxbc
