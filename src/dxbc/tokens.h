// Shader model 4/5 program tokens for the shader patches: opcodes, operand tokens, an operand parser.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace qvfr::dxbc::tokens {

// Shader model 4/5 token format (d3d11TokenizedProgramFormat.hpp).
enum : uint32_t {
    kOpAdd = 0x00,
    kOpAnd = 0x01,
    kOpDiv = 0x0E,
    kOpDp4 = 0x11,
    kOpElse = 0x12,
    kOpEndIf = 0x15,
    kOpIf = 0x1F,
    kOpIadd = 0x1E,
    kOpIeq = 0x20,
    kOpIshl = 0x29,
    kOpLd = 0x2D,
    kOpLdMs = 0x2E,
    kOpMad = 0x32,
    kOpMin = 0x33,
    kOpCustomData = 0x35,
    kOpMov = 0x36,
    kOpMovc = 0x37,
    kOpMul = 0x38,
    kOpResinfo = 0x3D,
    kOpSample = 0x45,
    kOpSampleD = 0x49,
    kOpSampleB = 0x4A,
    kOpUmin = 0x54,
    kOpUshr = 0x55,
    kOpUtof = 0x56,
    kOpDclResource = 0x58,
    kOpDclConstantBuffer = 0x59,
    kOpDclInputPs = 0x62,
    kOpDclInputPsSgv = 0x63,
    kOpDclInputPsSiv = 0x64,
    kOpDclOutput = 0x65,
    kOpDclOutputSiv = 0x67,
    kOpDclTemps = 0x68,
    kOpDclGlobalFlags = 0x6A,
    kOpLod = 0x6C,
    kOpGather4 = 0x6D,
    kOpSamplePos = 0x6E,
    kOpSampleInfo = 0x6F,
    kOpInterfaceCall = 0x78,
    kOpBufInfo = 0x79,
    kOpGather4C = 0x7E,
    kOpGather4Po = 0x7F,
    kOpGather4PoC = 0x80,
    kOpDclResourceRaw = 0xA1,
    kOpDclResourceStructured = 0xA2,
    kOpEvalSnapped = 0xCB,
    kOpEvalCentroid = 0xCD,
};
enum : uint32_t {
    kOperandTemp = 0,
    kOperandInput = 1,
    kOperandImm32 = 4,
    kOperandImm64 = 5,
    kOperandResource = 7,
    kOperandConstantBuffer = 8,
};
constexpr uint32_t kPixelShader = 0;
constexpr uint32_t kNameRenderTargetArrayIndex = 4;  // D3D_NAME_RENDER_TARGET_ARRAY_INDEX
constexpr uint32_t kTypeUint32 = 1;
constexpr uint32_t kInterpolationConstant = 1;
constexpr uint32_t kTestNonZero = 1u << 18;
constexpr uint32_t kFloatOne = 0x3F800000;
constexpr uint32_t kSitTexture = 2;  // D3D_SIT_TEXTURE

constexpr uint32_t Swz(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { return a | (b << 2) | (c << 4) | (d << 6); }
constexpr uint32_t kXyzw = Swz(0, 1, 2, 3);
// A 4-component operand with a 1D immediate index: mask (destinations) or swizzle (sources).
constexpr uint32_t Dst(uint32_t type, uint32_t mask) { return 2u | (mask << 4) | (type << 12) | (1u << 20); }
constexpr uint32_t Src(uint32_t type, uint32_t swz) { return 2u | (1u << 2) | (swz << 4) | (type << 12) | (1u << 20); }
constexpr uint32_t Select1(uint32_t type, uint32_t comp) { return 2u | (2u << 2) | (comp << 4) | (type << 12) | (1u << 20); }
constexpr uint32_t kSrcCbXyzw = 0x00208E46;  // cb#[#].xyzw, 2D immediate index
constexpr uint32_t kSrcCbX = 2u | (2u << 2) | (8u << 12) | (2u << 20);  // cb#[#].x
// cb#[r#.<comp> + #].xyzw: followed by the slot, the immediate, Select1(kOperandTemp, comp) and the temp.
constexpr uint32_t kSrcCbRelXyzw = kSrcCbXyzw | (3u << 25);
constexpr uint32_t kDynamicIndexed = 0x800;  // dcl_constantbuffer
constexpr uint32_t kSrcImm1 = 0x00004001;                                // l(a), followed by 1 value
constexpr uint32_t kSrcImm4 = 0x00004002;    // l(a, b, c, d), followed by 4 values

inline uint32_t Opcode(uint32_t tok) { return tok & 0x7FF; }
inline bool IsDeclaration(uint32_t op) { return (op >= 0x58 && op <= 0x6A) || (op >= 0x8F && op <= 0xA2) || op == 0xCE; }

inline uint32_t InstrLength(const uint32_t* t, size_t avail) {
    if (Opcode(t[0]) == kOpCustomData) return avail >= 2 ? t[1] : 0;
    uint32_t len = (t[0] >> 24) & 0x7F;
    if (len == 0 && avail >= 2) len = t[1];  // long declarations keep the length in the next token
    return len;
}

// One top-level operand of an instruction.
struct Operand {
    size_t at = 0, len = 0;  // in tokens, from the instruction start
    uint32_t type = 0;
    bool immIndex = false;  // 1D immediate index
    uint32_t index = 0;
    uint32_t token = 0;
    size_t indexAt = 0;  // the index token, from the instruction start (immIndex)
    bool immIndex2 = false;  // 2D immediate index (cb#[#])
    uint32_t index2[2] = {};
};

// Parses operands and finds every register operand with a 1D immediate index, at any depth (relative indices hold
// operands of their own).
struct OperandParser {
    bool error = false;
    bool relativeInput = false;  // an input register with a relative index
    // Every input register operand with a 1D immediate index: positions of its token and index token.
    std::vector<std::pair<size_t, size_t>> inputs;
    std::vector<uint32_t> relativeConstants;  // slots of constant buffer operands with a relative index
    bool nestedConstant = false;              // a constant inside a relative index

    size_t Parse(const uint32_t* t, size_t base, size_t avail, Operand* top) {
        if (avail == 0) return Fail();
        const uint32_t tok = t[base];
        size_t n = 1;
        for (bool ext = (tok >> 31) != 0; ext; ++n) {
            if (n >= avail) return Fail();
            ext = (t[base + n] >> 31) != 0;
        }
        const uint32_t type = (tok >> 12) & 0xFF;
        const uint32_t comps = tok & 3;
        const uint32_t dim = (tok >> 20) & 3;
        if (top) {
            top->type = type;
            top->token = tok;
        }
        if (type == kOperandImm32) n += comps == 2 ? 4 : 1;
        if (type == kOperandImm64) n += comps == 2 ? 8 : 2;
        if (type == kOperandConstantBuffer) {
            nestedConstant = nestedConstant || !top;
            if (dim != 2 || ((tok >> 22) & 7) != 0 || n >= avail) return Fail();
            if (((tok >> 25) & 7) != 0) relativeConstants.push_back(t[base + n]);
        }
        if (top && dim == 2 && ((tok >> 22) & 7) == 0 && ((tok >> 25) & 7) == 0 && n + 1 < avail) {
            top->immIndex2 = true;
            top->index2[0] = t[base + n];
            top->index2[1] = t[base + n + 1];
        }
        for (uint32_t d = 0; d < dim; ++d) {
            const uint32_t rep = (tok >> (22 + 3 * d)) & 7;
            if (d == 0 && dim == 1 && rep == 0) {
                if (n >= avail) return Fail();
                if (top) {
                    top->immIndex = true;
                    top->index = t[base + n];
                    top->indexAt = base + n;
                }
                if (type == kOperandInput) inputs.emplace_back(base, base + n);
            } else if (type == kOperandInput && rep != 0) {
                relativeInput = true;
            }
            switch (rep) {
                case 0: n += 1; break;
                case 1: n += 2; break;
                case 2: n += Sub(t, base + n, avail - n); break;
                case 3: n += 1; n += n <= avail ? Sub(t, base + n, avail - n) : Fail(); break;
                case 4: n += 2; n += n <= avail ? Sub(t, base + n, avail - n) : Fail(); break;
                default: return Fail();
            }
            if (error) return Fail();
        }
        return n <= avail ? n : Fail();
    }
    size_t Sub(const uint32_t* t, size_t base, size_t avail) { return Parse(t, base, avail, nullptr); }
    size_t Fail() {
        error = true;
        return 1u << 30;
    }
};

// The operands of one instruction (not a declaration). False: cannot parse.
inline bool ParseInstruction(const std::vector<uint32_t>& ins, std::vector<Operand>& ops, OperandParser& p) {
    ops.clear();
    size_t k = 1;
    for (bool ext = (ins[0] >> 31) != 0; ext && k < ins.size(); ++k) ext = (ins[k] >> 31) != 0;
    while (k < ins.size()) {
        Operand o;
        o.at = k;
        o.len = p.Parse(ins.data(), k, ins.size() - k, &o);
        if (p.error) return false;
        ops.push_back(o);
        k += o.len;
    }
    return k == ins.size();
}

}  // namespace qvfr::dxbc::tokens
