#include "constant_reads.h"

#include <algorithm>
#include <map>
#include <utility>

#include "dxbc.h"
#include "tokens.h"

namespace qvfr::dxbc {

using namespace tokens;

namespace {

// The lanes of a source operand an instruction uses: by the dot products' width, else by the destination's mask where
// the instruction works on each component alone, else all.
uint32_t UsedLanes(uint32_t op, const std::vector<Operand>& ops) {
    constexpr uint32_t kDp2 = 0x0F, kDp3 = 0x10;
    if (op == kDp2) return 0x3;
    if (op == kDp3) return 0x7;
    if (op == kOpDp4 || ops.empty()) return 0xF;
    const bool sampling = op == kOpLd || op == kOpLdMs || op == kOpLod || (op >= kOpSample && op <= kOpSampleB) ||
                          op == kOpGather4 || op == kOpGather4C || op == kOpGather4Po || op == kOpGather4PoC ||
                          op == kOpResinfo;
    if (sampling) return 0xF;
    uint32_t mask = 0;
    for (const Operand& o : ops) {  // two destinations: sincos, udiv, imul, ...
        const bool masked = (o.token & 3) == 2 && ((o.token >> 2) & 3) == 0;
        if (!masked) break;
        mask |= (o.token >> 4) & 0xF;
    }
    return mask ? mask : 0xF;
}

}  // namespace

bool ReadConstants(const void* code, size_t size, std::vector<ConstantRead>& out) {
    out.clear();
    std::vector<Chunk> chunks;
    if (!Parse(code, size, chunks, nullptr)) return false;
    std::vector<ConstantVariable> vars;
    ReadConstantVariables(chunks, vars, nullptr);
    const Chunk* shex = Find(chunks, FourCC('S', 'H', 'E', 'X'));
    if (!shex) shex = Find(chunks, FourCC('S', 'H', 'D', 'R'));
    if (!shex || shex->data.size() < 8 || shex->data.size() % 4) return false;
    std::vector<uint32_t> t(shex->data.size() / 4);
    memcpy(t.data(), shex->data.data(), shex->data.size());
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> regs;  // slot, register: components
    std::vector<uint32_t> relative;
    std::map<uint32_t, uint32_t> indexed;  // slot: lanes
    std::vector<Operand> ops;
    for (size_t pc = 2; pc < t.size();) {
        const uint32_t op = Opcode(t[pc]), len = InstrLength(&t[pc], t.size() - pc);
        if (len == 0 || pc + len > t.size()) return false;
        const std::vector<uint32_t> ins(t.begin() + pc, t.begin() + pc + len);
        pc += len;
        if (op == kOpCustomData || IsDeclaration(op)) continue;
        OperandParser p;
        if (!ParseInstruction(ins, ops, p)) return false;
        relative.insert(relative.end(), p.relativeConstants.begin(), p.relativeConstants.end());
        const uint32_t lanes = UsedLanes(op, ops);
        for (const Operand& o : ops) {
            if (o.type != kOperandConstantBuffer) continue;
            const uint32_t mode = (o.token >> 2) & 3, sel = (o.token >> 4) & 0xFF;
            uint32_t mask = 0;
            for (uint32_t c = 0; c < 4; ++c)
                if (mode == 2)
                    mask |= 1u << (sel & 3);
                else if (lanes & (1u << c))
                    mask |= 1u << ((sel >> (2 * c)) & 3);
            if (o.immIndex2) {
                regs[{o.index2[0], o.index2[1]}] |= mask;
                continue;
            }
            size_t at = o.at + 1;
            for (bool ext = (o.token >> 31) != 0; ext && at < ins.size(); ++at) ext = (ins[at] >> 31) != 0;
            if (at + 1 >= ins.size()) return false;
            const uint32_t kind = (o.token >> 25) & 7;  // 2: a register, 3: a number and a register
            const uint32_t row = kind == 3 ? ins[at + 1] : 0;
            indexed[ins[at]] |= kind <= 3 && row < 8 ? mask << (4 * row) : ~0u;
        }
    }
    auto name = [&](uint32_t slot, uint32_t at) {
        for (const auto& v : vars)
            if (v.slot == slot && at >= v.start && at < v.start + v.size) return v.name;
        return std::string();
    };
    for (const auto& [key, mask] : regs)
        for (uint32_t c = 0; c < 4; ++c) {
            if (!(mask & (1u << c))) continue;
            const uint32_t at = key.second * 16 + c * 4;
            const std::string n = name(key.first, at);
            if (!out.empty() && out.back().slot == key.first && out.back().at + out.back().bytes == at && at % 16 && out.back().name == n)
                out.back().bytes += 4;
            else
                out.push_back({key.first, at, 4, n});
        }
    std::sort(relative.begin(), relative.end());
    relative.erase(std::unique(relative.begin(), relative.end()), relative.end());
    for (const uint32_t slot : relative)
        for (const auto& v : vars)
            if (v.slot == slot && v.used) out.push_back({slot, v.start, v.size, v.name, true, indexed.count(slot) ? indexed[slot] : ~0u});
    std::sort(out.begin(), out.end(), [](const ConstantRead& a, const ConstantRead& b) { return std::pair(a.slot, a.at) < std::pair(b.slot, b.at); });
    return true;
}

}  // namespace qvfr::dxbc
