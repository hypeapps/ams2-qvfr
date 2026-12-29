#include "mvr_patch.h"

#include <algorithm>
#include <cstring>
#include <initializer_list>

#include "dxbc.h"

namespace qvfr::dxbc {
namespace {

// Shader model 4/5 token format (d3d11TokenizedProgramFormat.hpp).
enum : uint32_t {
    kOpAnd = 0x01,
    kOpDp4 = 0x11,
    kOpCustomData = 0x35,
    kOpMov = 0x36,
    kOpMovc = 0x37,
    kOpIeq = 0x20,
    kOpIshl = 0x29,
    kOpUshr = 0x55,
    kOpRet = 0x3E,
    kOpRetc = 0x3F,
    kOpDclConstantBuffer = 0x59,
    kOpDclInputSgv = 0x60,
    kOpDclOutput = 0x65,
    kOpDclOutputSgv = 0x66,
    kOpDclOutputSiv = 0x67,
    kOpDclTemps = 0x68,
    kOpDclGlobalFlags = 0x6A,
    kOpInterfaceCall = 0x78,  // D3D11_SB_OPCODE_INTERFACE_CALL (0x89 is firstbit_shi)
};
enum : uint32_t { kOperandTemp = 0, kOperandInput = 1, kOperandOutput = 2, kOperandImm32 = 4, kOperandImm64 = 5 };
constexpr uint32_t kVertexShader = 1;
constexpr uint32_t kNameUndefined = 0, kNamePosition = 1, kNameClipDistance = 2, kNameCullDistance = 3;
constexpr uint32_t kNameRenderTargetArrayIndex = 4, kNameViewportArrayIndex = 5, kNameInstanceId = 8;  // D3D_NAME
// MvrApi::Instanced: the output register of the viewport, below kViewReg.
constexpr uint32_t kViewportReg = kViewReg - 1;
// The SFI0 chunk's flag of a vertex shader that writes the slice or the viewport.
constexpr uint32_t kFeatureSliceFromAnyShader = 0x2000;
constexpr uint32_t kTypeUint32 = 1, kTypeFloat32 = 3;
constexpr uint32_t kFloatOne = 0x3F800000;

// Operand tokens used by the inserted code.
constexpr uint32_t kDstOutputXyzw = 0x001020F2;  // o#.xyzw, 1D immediate index
constexpr uint32_t kSrcTempXyzw = 0x00100E46;    // r#.xyzw
constexpr uint32_t kSrcCbXyzw = 0x00208E46;      // cb#[#].xyzw, 2D immediate index
constexpr uint32_t kSrcCbRelXyzw = kSrcCbXyzw | (3u << 25);  // cb#[r#.c + #].xyzw: slot, immediate, SrcTempSel(c), temp
constexpr uint32_t kDynamicIndexed = 0x800;      // dcl_constantbuffer
constexpr uint32_t kSrcImm4 = 0x00004002;        // l(a, b, c, d), followed by 4 values
constexpr uint32_t kSrcImm1 = 0x00004001;        // l(a), followed by 1 value
constexpr uint32_t kSrcCbX = 0x0020800A;         // cb#[#].x
constexpr uint32_t kSrcTempXxxx = 0x00100006;    // r#.xxxx
constexpr uint32_t kDstTempX = 0x00100012;       // r#.x
constexpr uint32_t kDstTempXyzw = 0x001000F2;    // r#.xyzw
constexpr uint32_t kDstInputX = 0x00101012;      // v#.x
constexpr uint32_t kSrcInputX = 0x0010100A;      // v#.x
constexpr uint32_t SrcCbSel(uint32_t c) { return 0x0020800A | (c << 4); }               // cb#[#].x / .y / .z / .w
constexpr uint32_t SrcTempRep(uint32_t c) { return 0x00100006 | (0x55u * c << 4); }     // r#.xxxx / .yyyy / ...
constexpr uint32_t SrcTempSel(uint32_t c) { return 0x0010000A | (c << 4); }             // r#.x / .y / .z / .w
constexpr uint32_t DstOutputComp(uint32_t c) { return 0x00102002 | ((1u << c) << 4); }  // o#.x / .y / .z / .w
constexpr uint32_t DstTempComp(uint32_t c) { return 0x00100002 | ((1u << c) << 4); }    // r#.x / .y / .z / .w

uint32_t Opcode(uint32_t tok) { return tok & 0x7FF; }

bool IsDeclaration(uint32_t op) { return (op >= 0x58 && op <= 0x6A) || (op >= 0x8F && op <= 0xA2) || op == 0xCE; }

uint32_t InstrLength(const uint32_t* t, size_t avail) {
    if (Opcode(t[0]) == kOpCustomData) return avail >= 2 ? t[1] : 0;
    uint32_t len = (t[0] >> 24) & 0x7F;
    if (len == 0 && avail >= 2) len = t[1];  // long declarations keep the length in the next token
    return len;
}

struct Walker {
    uint32_t posReg = 0, tempReg = 0, rewritten = 0;
    // Reads of input register instanceReg go to instanceTemp (instanceTemp 0: none; temp 0 is never the patch's).
    uint32_t instanceReg = 0, instanceTemp = 0;
    bool error = false;

    // Returns the operand length in tokens; rewrites writes to the position output and reads of the instance number to
    // temp registers.
    size_t Operand(uint32_t* t, size_t avail) {
        if (avail == 0) return Fail();
        const uint32_t tok = t[0];
        size_t n = 1;
        for (bool ext = (tok >> 31) != 0; ext; ++n) {
            if (n >= avail) return Fail();
            ext = (t[n] >> 31) != 0;
        }
        const uint32_t type = (tok >> 12) & 0xFF;
        const uint32_t comps = tok & 3;
        const uint32_t dim = (tok >> 20) & 3;
        if (type == kOperandOutput && dim == 1) {
            const uint32_t rep = (tok >> 22) & 7;
            if (rep != 0) return Fail();  // relatively indexed output: not handled
            if (n >= avail) return Fail();
            if (t[n] == posReg) {
                t[0] = (tok & ~(0xFFu << 12)) | (kOperandTemp << 12);
                t[n] = tempReg;
                ++rewritten;
            }
            return n + 1;
        }
        if (type == kOperandInput && dim == 1 && instanceTemp) {
            if (((tok >> 22) & 7) != 0) return Fail();  // relatively indexed input: not handled
            if (n >= avail) return Fail();
            if (t[n] == instanceReg) {
                t[0] = (tok & ~(0xFFu << 12)) | (kOperandTemp << 12);
                t[n] = instanceTemp;
            }
            return n + 1;
        }
        if (type == kOperandImm32) n += comps == 2 ? 4 : 1;
        if (type == kOperandImm64) n += comps == 2 ? 8 : 2;
        for (uint32_t d = 0; d < dim; ++d) {
            const uint32_t rep = (tok >> (22 + 3 * d)) & 7;
            switch (rep) {
                case 0: n += 1; break;
                case 1: n += 2; break;
                case 2: n += Sub(t, n, avail); break;
                case 3: n += 1; n += Sub(t, n, avail); break;
                case 4: n += 2; n += Sub(t, n, avail); break;
                default: return Fail();
            }
        }
        return n <= avail ? n : Fail();
    }

    size_t Sub(uint32_t* t, size_t at, size_t avail) { return at < avail ? Operand(t + at, avail - at) : Fail(); }
    size_t Fail() {
        error = true;
        return 1u << 30;
    }
};

void SetErr(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

}  // namespace

std::string MvrPositionSemantic(uint32_t view) { return "NV_POSITION_VIEW_" + std::to_string(view) + "_SEMANTIC"; }
std::string MvrClipSemantic(uint32_t view) { return "NV_CLIP_DISTANCE_0_VIEW_" + std::to_string(view) + "_SEMANTIC"; }

bool PatchVsForMvr(const void* code, size_t size, const MvrVsPatchOptions& opt, std::vector<uint8_t>& out,
                   MvrVsPatchInfo* info, std::string* err) {
    if (opt.extraViews < 1 || opt.extraViews > 3) return SetErr(err, "extraViews must be 1..3"), false;
    if (opt.cbSlot > 13) return SetErr(err, "cbSlot must be 0..13"), false;
    const bool instanced = opt.api == MvrApi::Instanced;
    if (instanced && (opt.clip || (opt.view0 && !opt.pairs)))
        return SetErr(err, "Instanced takes no clip distances and no view 0 transform"), false;
    if (opt.eyes && (!instanced || opt.extraViews != kEyeViews - 1))
        return SetErr(err, "eyes takes Instanced with 3 extra views"), false;
    if (opt.pairs && !opt.eyes) return SetErr(err, "pairs takes eyes"), false;
    if (instanced && opt.extraViews == 2) return SetErr(err, "Instanced takes 1 or 3 extra views"), false;
    std::vector<Chunk> chunks;
    if (!Parse(code, size, chunks, err)) return false;
    Chunk* shex = Find(chunks, FourCC('S', 'H', 'E', 'X'));
    if (!shex) shex = Find(chunks, FourCC('S', 'H', 'D', 'R'));
    Chunk* osgn = Find(chunks, FourCC('O', 'S', 'G', 'N'));
    if (!shex) return SetErr(err, "no SHEX/SHDR chunk"), false;
    if (!osgn) return SetErr(err, "no OSGN chunk (OSG1/OSG5 not supported)"), false;
    Chunk* isgn = instanced ? Find(chunks, FourCC('I', 'S', 'G', 'N')) : nullptr;
    if (instanced && !isgn) return SetErr(err, "no ISGN chunk (ISG1 not supported)"), false;

    // Output signature: find the position register and append the extra views after the last output register.
    std::vector<SigElement> sig;
    if (!ReadSignature(*osgn, sig, err)) return false;
    MvrVsPatchInfo inf;
    bool havePos = false;
    uint32_t maxReg = 0;
    for (const auto& e : sig) {
        if (e.systemValue == kNamePosition) {
            if (havePos) return SetErr(err, "more than one SV_Position output"), false;
            havePos = true;
            inf.positionReg = e.reg;
        }
        if (e.name.rfind("NV_", 0) == 0) return SetErr(err, "shader already has NV outputs"), false;
        if ((opt.clip || opt.pairs) && (e.systemValue == kNameClipDistance || e.systemValue == kNameCullDistance))
            return SetErr(err, "shader already has clip or cull distance outputs"), false;
        if (instanced && (e.systemValue == kNameRenderTargetArrayIndex || e.systemValue == kNameViewportArrayIndex))
            return SetErr(err, "shader already writes the render target array or viewport index"), false;
        maxReg = std::max(maxReg, e.reg);
    }
    if (!havePos) return SetErr(err, "no SV_Position output"), false;
    // New registers in the order the HLSL MVR shaders get them: view 0 outputs (clip distance) first, then per view.
    inf.firstNewOutputReg = maxReg + 1;
    inf.clipReg = opt.clip ? inf.firstNewOutputReg : 0;
    inf.viewPositionReg = instanced ? 0 : inf.firstNewOutputReg + (opt.clip ? 1 : 0);
    inf.viewClipReg = opt.clip ? inf.viewPositionReg + opt.extraViews : 0;
    const uint32_t newRegs = opt.extraViews * (opt.clip ? 2 : 1) + (opt.clip ? 1 : 0);
    if (instanced ? maxReg + (opt.pairs ? 3 : 0) >= kSliceReg : inf.firstNewOutputReg + newRegs > 32)
        return SetErr(err, "no free output registers"), false;
    if (opt.pairs) {
        inf.clipReg = inf.firstNewOutputReg;
        inf.viewPositionReg = inf.clipReg + 1;
        inf.viewClipReg = inf.clipReg + 2;
    }
    auto addElement = [&](const std::string& name, uint32_t sv, uint32_t reg) {
        SigElement e;
        e.name = name;
        e.systemValue = sv;
        e.componentType = kTypeFloat32;
        e.reg = reg;
        e.mask = 0xF;
        e.rwMask = 0;
        sig.push_back(e);
    };
    if (opt.clip || opt.pairs) addElement("SV_ClipDistance", kNameClipDistance, inf.clipReg);
    if (opt.pairs) {  // the signature goes by register: before the slice's
        addElement(MvrPositionSemantic(1), kNameUndefined, inf.viewPositionReg);
        addElement(MvrClipSemantic(1), kNameUndefined, inf.viewClipReg);
    }
    std::vector<SigElement> inputs;
    uint32_t instanceReg = 0;
    bool ownInstance = false;  // the shader has SV_InstanceID already
    if (instanced) {
        auto addUint = [&](const char* name, uint32_t sv, uint32_t reg) {
            addElement(name, sv, reg);
            sig.back().componentType = kTypeUint32;
            sig.back().mask = 0x1;
            sig.back().rwMask = 0xE;
        };
        addUint("SV_RenderTargetArrayIndex", kNameRenderTargetArrayIndex, kSliceReg);
        if (!opt.pairs) {
            addUint("SV_ViewportArrayIndex", kNameViewportArrayIndex, kViewportReg);
            addUint(kViewSemantic, kNameUndefined, kViewReg);
        }
        if (!ReadSignature(*isgn, inputs, err)) return false;
        for (const auto& e : inputs) {
            if (e.systemValue == kNameInstanceId) {
                ownInstance = true;
                instanceReg = e.reg;
            } else if (!ownInstance) {
                instanceReg = std::max(instanceReg, e.reg + 1);
            }
        }
        for (const auto& e : inputs)
            if (ownInstance && e.reg == instanceReg && e.systemValue != kNameInstanceId)
                return SetErr(err, "SV_InstanceID shares its register"), false;
        if (instanceReg >= 32) return SetErr(err, "no free input register"), false;
        if (!ownInstance) {
            SigElement e;
            e.name = "SV_InstanceID";
            e.systemValue = kNameInstanceId;
            e.componentType = kTypeUint32;
            e.reg = instanceReg;
            e.mask = e.rwMask = 0x1;
            inputs.push_back(e);
        }
    }
    for (uint32_t v = 1; v <= opt.extraViews && !instanced; ++v)
        addElement(MvrPositionSemantic(v), kNameUndefined, inf.viewPositionReg + v - 1);
    if (opt.clip)
        for (uint32_t v = 1; v <= opt.extraViews; ++v)
            addElement(MvrClipSemantic(v), kNameUndefined, inf.viewClipReg + v - 1);

    // Program tokens.
    if (shex->data.size() % 4 || shex->data.size() < 8) return SetErr(err, "bad program chunk size"), false;
    std::vector<uint32_t> in(shex->data.size() / 4);
    memcpy(in.data(), shex->data.data(), shex->data.size());
    if ((in[0] >> 16) != kVertexShader) return SetErr(err, "not a vertex shader"), false;
    if (in[1] != in.size()) return SetErr(err, "program length does not match the chunk"), false;
    if (instanced && ((in[0] >> 4) & 0xF) < 5) return SetErr(err, "shader model below 5"), false;  // no register 31

    // Pass 1: declarations (insertion points, temp count, constant buffer slot in use).
    size_t lastCb = 0, firstOutput = 0, lastOutput = 0, globalFlagsEnd = 2, tempsAt = 0, firstInstr = 0;
    bool haveTemps = false, instanceDeclared = false;
    for (size_t pc = 2; pc < in.size();) {
        const uint32_t op = Opcode(in[pc]);
        const uint32_t len = InstrLength(&in[pc], in.size() - pc);
        if (len == 0 || pc + len > in.size()) return SetErr(err, "bad instruction length"), false;
        if (!IsDeclaration(op) && op != kOpCustomData) {
            firstInstr = pc;
            break;
        }
        if (op == kOpDclConstantBuffer) {
            if (len < 4) return SetErr(err, "bad constant buffer declaration"), false;
            if (in[pc + 2] == opt.cbSlot) return SetErr(err, kSlotUsed), false;
            lastCb = pc + len;
        } else if (op == kOpDclOutput || op == kOpDclOutputSgv || op == kOpDclOutputSiv) {
            if (!firstOutput) firstOutput = pc;
            lastOutput = pc + len;
        } else if (op == kOpDclInputSgv && len >= 4 && in[pc + 3] == kNameInstanceId) {
            instanceDeclared = true;
        } else if (op == kOpDclTemps) {
            haveTemps = true;
            tempsAt = pc;
            inf.tempReg = in[pc + 1];
        } else if (op == kOpDclGlobalFlags) {
            globalFlagsEnd = pc + len;
        }
        pc += len;
    }
    if (!firstInstr) return SetErr(err, "no instructions"), false;
    if (!lastOutput) return SetErr(err, "no output declarations"), false;
    if (!haveTemps) inf.tempReg = 0;
    inf.scratchReg = opt.view0 || instanced ? inf.tempReg + 1 : 0;
    uint32_t newTemps = instanced ? (ownInstance ? 5 : 4) : opt.view0 ? 3 : 1;
    EyeConstants eyes;
    std::vector<uint32_t> eyePrologue;
    if (opt.eyes) {
        EyeConstants::Options eo;
        eo.cbSlot = opt.cbSlot;
        eo.cameraRow = opt.EyeCameraRow();
        eo.object = true;
        eo.clipRow = opt.EyeClipRow();
        eo.clipOffsetRow = opt.EyeClipOffsetRow();
        eo.viewRow = opt.EyeViewRow();
        if (!eyes.Scan(chunks, in, firstInstr, eo, err)) return false;
        inf.eyeConstants = eyes.Count();
        if (eyes.Count()) {
            // ieq e.y, cb[K].x, l(magic); and e.x, v_instance.x, l(1); and e.x, e.x, e.y
            const uint32_t e = inf.tempReg + newTemps;
            newTemps += 1 + eyes.Count();
            eyePrologue = {kOpIeq | (8u << 24), DstTempComp(1), e, kSrcCbX, opt.cbSlot, opt.ViewKeyRow(), kSrcImm1, kMvrVsMagic,
                           kOpAnd | (7u << 24), kDstTempX, e, kSrcInputX, instanceReg, kSrcImm1, 1,
                           kOpAnd | (7u << 24), kDstTempX, e, SrcTempSel(0), e, SrcTempSel(1), e};
            eyes.Prologue(e + 1, e, eyePrologue);
        }
    }
    const size_t cbInsert = lastCb ? lastCb : globalFlagsEnd;
    // The instance number the shader itself gets: i.y = the key; i.x = i.y ? v_instance.x / views : v_instance.x.
    const uint32_t ownTemp = ownInstance ? inf.tempReg + 4 : 0;
    const std::vector<uint32_t> prologue = {
        kOpIeq | (8u << 24), DstTempComp(1), ownTemp, kSrcCbX, opt.cbSlot, opt.ViewKeyRow(), kSrcImm1, kMvrVsMagic,
        kOpUshr | (7u << 24), kDstTempX, ownTemp, kSrcInputX, instanceReg, kSrcImm1, opt.extraViews > 1 && !opt.pairs ? 2u : 1u,
        kOpMovc | (9u << 24), kDstTempX, ownTemp, SrcTempSel(1), ownTemp, SrcTempSel(0), ownTemp, kSrcInputX, instanceReg};

    const uint32_t rows = MvrVsPatchOptions::RowsPerView(opt.clip);
    const uint32_t cbDecl[4] = {kOpDclConstantBuffer | (opt.pairs ? kDynamicIndexed : 0u) | (4u << 24), kSrcCbXyzw, opt.cbSlot, opt.Rows()};
    std::vector<uint32_t> outDecls;
    if (opt.clip || opt.pairs)  // dcl_output_siv o#.xyzw, clip_distance
        outDecls.insert(outDecls.end(), {kOpDclOutputSiv | (4u << 24), kDstOutputXyzw, inf.clipReg, kNameClipDistance});
    if (opt.pairs)
        outDecls.insert(outDecls.end(), {kOpDclOutput | (3u << 24), kDstOutputXyzw, inf.viewPositionReg,
                                         kOpDclOutput | (3u << 24), kDstOutputXyzw, inf.viewClipReg,
                                         kOpDclOutputSiv | (4u << 24), DstOutputComp(0), kSliceReg, kNameRenderTargetArrayIndex});
    else if (instanced)
        outDecls.insert(outDecls.end(),
                        {kOpDclOutputSiv | (4u << 24), DstOutputComp(0), kSliceReg, kNameRenderTargetArrayIndex,
                         kOpDclOutputSiv | (4u << 24), DstOutputComp(0), kViewportReg, kNameViewportArrayIndex,
                         kOpDclOutput | (3u << 24), DstOutputComp(0), kViewReg});
    for (uint32_t v = 0; v < opt.extraViews && !instanced; ++v)
        outDecls.insert(outDecls.end(), {kOpDclOutput | (3u << 24), kDstOutputXyzw, inf.viewPositionReg + v});
    if (opt.clip)
        for (uint32_t v = 0; v < opt.extraViews; ++v)
            outDecls.insert(outDecls.end(), {kOpDclOutput | (3u << 24), kDstOutputXyzw, inf.viewClipReg + v});
    std::vector<uint32_t> epilogue;
    auto dp4Rows = [&](uint32_t dstReg, uint32_t firstRow, bool temp = false) {
        for (uint32_t c = 0; c < 4; ++c)
            epilogue.insert(epilogue.end(), {kOpDp4 | (8u << 24), temp ? DstTempComp(c) : DstOutputComp(c), dstReg,
                                             kSrcCbXyzw, opt.cbSlot, firstRow + c, kSrcTempXyzw, inf.tempReg});
    };
    if (opt.pairs) {
        // g: the eye (.x), the key (.y), the eye's first row (.z), the slice (.w)
        const uint32_t g = inf.scratchReg + 1, key = opt.ViewKeyRow();
        auto add = [&](std::initializer_list<uint32_t> t) { epilogue.insert(epilogue.end(), t); };
        // ieq g.y, cb[K].x, l(magic); and g.x, v_instance.x, l(1); and g.x, g.x, g.y; ishl g.z, g.x, l(3);
        // movc g.w, g.x, cb[K].y, l(0)
        add({kOpIeq | (8u << 24), DstTempComp(1), g, kSrcCbX, opt.cbSlot, key, kSrcImm1, kMvrVsMagic});
        add({kOpAnd | (7u << 24), kDstTempX, g, kSrcInputX, instanceReg, kSrcImm1, 1});
        add({kOpAnd | (7u << 24), kDstTempX, g, SrcTempSel(0), g, SrcTempSel(1), g});
        add({kOpIshl | (7u << 24), DstTempComp(2), g, SrcTempSel(0), g, kSrcImm1, 3});
        add({kOpMovc | (10u << 24), DstTempComp(3), g, SrcTempSel(0), g, SrcCbSel(1), opt.cbSlot, key, kSrcImm1, 0});
        if (opt.view0) {  // dp4 o_pos.c, cb[M_0 + c], t; dp4 o_clip.c, cb[C_0 + c], t
            dp4Rows(inf.positionReg, opt.PairRow(2));
            dp4Rows(inf.clipReg, opt.PairRow(2) + 4);
        } else {
            add({kOpMov | (5u << 24), kDstOutputXyzw, inf.positionReg, kSrcTempXyzw, inf.tempReg});
            add({kOpMov | (8u << 24), kDstOutputXyzw, inf.clipReg, kSrcImm4, kFloatOne, kFloatOne, kFloatOne, kFloatOne});
        }
        // dp4 o_view1.c, cb[g.z + M + c], t; dp4 o_clip1.c, cb[g.z + C + c], t
        for (uint32_t c = 0; c < 8; ++c)
            add({kOpDp4 | (10u << 24), DstOutputComp(c & 3), c < 4 ? inf.viewPositionReg : inf.viewClipReg, kSrcCbRelXyzw,
                 opt.cbSlot, opt.PairRow(0) + c, SrcTempSel(2), g, kSrcTempXyzw, inf.tempReg});
        add({kOpMov | (5u << 24), DstOutputComp(0), kSliceReg, SrcTempSel(3), g});
    } else if (instanced) {
        // s: scratch, g: the view (.x), the key (.y), whether it is view v (.z) and the slice (.w), p: the view's position.
        const uint32_t s = inf.scratchReg, g = s + 1, p = s + 2, key = opt.ViewKeyRow();
        auto add = [&](std::initializer_list<uint32_t> t) { epilogue.insert(epilogue.end(), t); };
        // ieq g.y, cb[K].x, l(magic); and g.x, v_instance.x, l(views - 1); and g.x, g.x, g.y; mov g.w, l(0); mov p, t
        add({kOpIeq | (8u << 24), DstTempComp(1), g, kSrcCbX, opt.cbSlot, key, kSrcImm1, kMvrVsMagic});
        add({kOpAnd | (7u << 24), kDstTempX, g, kSrcInputX, instanceReg, kSrcImm1, opt.extraViews});
        add({kOpAnd | (7u << 24), kDstTempX, g, SrcTempSel(0), g, SrcTempSel(1), g});
        add({kOpMov | (5u << 24), DstTempComp(3), g, kSrcImm1, 0});
        add({kOpMov | (5u << 24), kDstTempXyzw, p, kSrcTempXyzw, inf.tempReg});
        for (uint32_t v = 0; v < opt.extraViews; ++v) {
            const uint32_t gate = opt.extraViews > 1 ? 2 : 0;
            if (gate) add({kOpIeq | (7u << 24), DstTempComp(2), g, SrcTempSel(0), g, kSrcImm1, v + 1});
            // movc g.w, g.gate, cb[K].yzw[v], g.w; dp4 s.c, cb[M_v + c], t; movc p, g.gate, s, p
            add({kOpMovc | (10u << 24), DstTempComp(3), g, SrcTempSel(gate), g, SrcCbSel(v + 1), opt.cbSlot, key,
                 SrcTempSel(3), g});
            if (opt.eyes && !FocusView(v + 1)) continue;  // outer R: the position is the right eye's already
            dp4Rows(s, rows * v, true);
            add({kOpMovc | (9u << 24), kDstTempXyzw, p, SrcTempRep(gate), g, kSrcTempXyzw, s, kSrcTempXyzw, p});
        }
        add({kOpMov | (5u << 24), kDstOutputXyzw, inf.positionReg, kSrcTempXyzw, p});
        add({kOpMov | (5u << 24), DstOutputComp(0), kSliceReg, SrcTempSel(3), g});
        add({kOpMov | (5u << 24), DstOutputComp(0), kViewportReg, SrcTempSel(0), g});
        add({kOpMov | (5u << 24), DstOutputComp(0), kViewReg, SrcTempSel(0), g});
    } else if (opt.view0) {
        // ieq g.x, cb[K].x, l(magic); dp4 s.c, cb[M_0 + c], t; movc o_pos.xyzw, g.xxxx, s.xyzw, t.xyzw
        const uint32_t s = inf.scratchReg, g = inf.scratchReg + 1, m0 = opt.View0Row();
        epilogue.insert(epilogue.end(), {kOpIeq | (8u << 24), kDstTempX, g, kSrcCbX, opt.cbSlot, opt.View0KeyRow(),
                                         kSrcImm1, kMvrVsMagic});
        dp4Rows(s, m0, true);
        epilogue.insert(epilogue.end(), {kOpMovc | (9u << 24), kDstOutputXyzw, inf.positionReg, kSrcTempXxxx, g,
                                         kSrcTempXyzw, s, kSrcTempXyzw, inf.tempReg});
        if (opt.clip) {
            // dp4 s.c, cb[C_0 + c], t; movc o_clip.xyzw, g.xxxx, s.xyzw, l(1, 1, 1, 1)
            dp4Rows(s, m0 + 4, true);
            epilogue.insert(epilogue.end(), {kOpMovc | (12u << 24), kDstOutputXyzw, inf.clipReg, kSrcTempXxxx, g,
                                             kSrcTempXyzw, s, kSrcImm4, kFloatOne, kFloatOne, kFloatOne, kFloatOne});
        }
    } else {
        epilogue.insert(epilogue.end(), {kOpMov | (5u << 24), kDstOutputXyzw, inf.positionReg, kSrcTempXyzw,
                                         inf.tempReg});
        if (opt.clip)  // view 0 keeps everything: mov o_clip.xyzw, l(1, 1, 1, 1)
            epilogue.insert(epilogue.end(), {kOpMov | (8u << 24), kDstOutputXyzw, inf.clipReg, kSrcImm4, kFloatOne,
                                             kFloatOne, kFloatOne, kFloatOne});
    }
    for (uint32_t v = 0; v < opt.extraViews && !instanced; ++v) {
        dp4Rows(inf.viewPositionReg + v, rows * v);
        if (opt.clip) dp4Rows(inf.viewClipReg + v, rows * v + 4);
    }

    // Pass 2: copy with insertions and operand rewrites.
    Walker w;
    w.posReg = inf.positionReg;
    w.tempReg = inf.tempReg;
    w.instanceReg = instanceReg;
    w.instanceTemp = ownTemp;
    std::vector<uint32_t> res(in.begin(), in.begin() + 2);
    for (size_t pc = 2; pc < in.size();) {
        if (pc == cbInsert) res.insert(res.end(), cbDecl, cbDecl + 4);
        if (pc == firstOutput && instanced && !instanceDeclared)  // dcl_input_sgv v#.x, instance_id
            res.insert(res.end(), {kOpDclInputSgv | (4u << 24), kDstInputX, instanceReg, kNameInstanceId});
        if (pc == lastOutput) {
            res.insert(res.end(), outDecls.begin(), outDecls.end());
            if (!haveTemps) res.insert(res.end(), {kOpDclTemps | (2u << 24), newTemps});
        }
        if (pc == firstInstr && ownTemp) res.insert(res.end(), prologue.begin(), prologue.end());
        if (pc == firstInstr) res.insert(res.end(), eyePrologue.begin(), eyePrologue.end());
        const uint32_t op = Opcode(in[pc]);
        const uint32_t len = InstrLength(&in[pc], in.size() - pc);
        if (len == 0 || pc + len > in.size()) return SetErr(err, "bad instruction length"), false;
        std::vector<uint32_t> ins(in.begin() + pc, in.begin() + pc + len);
        if (pc == tempsAt && haveTemps) ins[1] += newTemps;
        if (pc >= firstInstr && op != kOpCustomData && !IsDeclaration(op)) {
            if (op == kOpInterfaceCall) return SetErr(err, "interface calls are not supported"), false;
            size_t k = 1;
            for (bool ext = (ins[0] >> 31) != 0; ext && k < ins.size(); ++k) ext = (ins[k] >> 31) != 0;
            while (k < ins.size() && !w.error) k += w.Operand(&ins[k], ins.size() - k);
            if (w.error || k != ins.size())
                return SetErr(err, "cannot parse the operands of opcode " + std::to_string(op) + " at token " +
                                       std::to_string(pc)),
                       false;
            if (eyes.Count() && !eyes.Rewrite(ins, err)) return false;
            if (op == kOpRet || op == kOpRetc) {
                res.insert(res.end(), epilogue.begin(), epilogue.end());
                ++inf.returns;
            }
        }
        res.insert(res.end(), ins.begin(), ins.end());
        pc += len;
    }
    if (inf.returns == 0) return SetErr(err, "no ret instruction"), false;
    inf.rewrittenOperands = w.rewritten;
    if (inf.rewrittenOperands == 0) return SetErr(err, "position is never written"), false;
    res[1] = static_cast<uint32_t>(res.size());

    shex->data.resize(res.size() * 4);
    memcpy(shex->data.data(), res.data(), shex->data.size());
    *osgn = WriteSignature(osgn->fourcc, sig);
    if (instanced) {
        *isgn = WriteSignature(isgn->fourcc, inputs);
        Chunk* sfi = Find(chunks, FourCC('S', 'F', 'I', '0'));
        if (!sfi) {  // the last use of shex, osgn and isgn is above: a new chunk moves the others
            Chunk c;
            c.fourcc = FourCC('S', 'F', 'I', '0');
            c.data.resize(8);
            chunks.push_back(c);
            sfi = &chunks.back();
        }
        if (sfi->data.size() < 4) return SetErr(err, "bad SFI0 chunk"), false;
        uint32_t flags = 0;
        memcpy(&flags, sfi->data.data(), 4);
        flags |= kFeatureSliceFromAnyShader;
        memcpy(sfi->data.data(), &flags, 4);
    }
    out = Build(chunks);
    if (info) *info = inf;
    return true;
}

}  // namespace qvfr::dxbc
