// The engine's forward draw queue (a view's context: count, begin, cursor; 24 B per entry) cut down to its type 3
// objects, the ones its forward recording draws after the velocity pass. A type is the constant the object's virtual
// +0xa0 returns, read from its code (mov eax, imm32; ret), never called.
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

#include "hooks.h"

namespace qvfr::latequeue {

struct Entry {
    uint16_t layer, zero;
    uint32_t pad;
    uint64_t obj, param;
};
static_assert(sizeof(Entry) == 24);

constexpr size_t kObjFlags = 0x10;     // bit 35: drawn into the low-resolution target
constexpr size_t kVtType = 0xa0;
constexpr uint32_t kLateType = 3;
constexpr uint32_t kNoType = 0xffffffffu;

// The type of the objects of this vtable; kNoType when the code is not the constant getter.
inline uint32_t ReadType(uint64_t vt) {
    uint64_t fn = 0;
    uint8_t code[6] = {};
    if (!hooks::TryRead((const void*)(vt + kVtType), &fn, 8) || !hooks::TryRead((const void*)fn, code, sizeof(code)) ||
        code[0] != 0xB8 || code[5] != 0xC3)
        return kNoType;
    uint32_t type;
    memcpy(&type, code + 1, 4);
    return type;
}

struct Cut {
    std::vector<Entry> saved;  // the first entries, overwritten by the kept ones
    uint32_t kept = 0, low = 0, unknown = 0;  // type 3, of them with bit 35; entries of no readable type
};

// Moves the type 3 entries of the queue to its front, in their order (cut.kept of them). False: an entry or the queue
// could not be read; the queue is as it was.
inline bool CutToLate(uint64_t begin, uint32_t count, Cut& cut) {
    cut.saved.clear();
    cut.kept = cut.low = cut.unknown = 0;
    static std::vector<Entry> all, late;  // render thread
    late.clear();
    all.resize(count);
    if (count && !hooks::TryRead((const void*)begin, all.data(), count * sizeof(Entry))) return false;
    struct Known {
        uint64_t vt = 0;
        uint32_t type = kNoType;
    } known[8];
    unsigned next = 0;
    for (const Entry& e : all) {
        uint64_t o[3];
        if (!e.obj || !hooks::TryRead((const void*)e.obj, o, sizeof(o))) return false;
        const Known* k = nullptr;
        for (const Known& x : known)
            if (x.vt == o[0]) {
                k = &x;
                break;
            }
        if (!k) {
            Known& x = known[next++ % 8];
            x.vt = o[0];
            x.type = ReadType(o[0]);
            k = &x;
        }
        if (k->type == kNoType) ++cut.unknown;
        if (k->type != kLateType) continue;
        cut.low += (unsigned)((o[kObjFlags / 8] >> 35) & 1);
        late.push_back(e);
    }
    cut.kept = (uint32_t)late.size();
    cut.saved.assign(all.begin(), all.begin() + cut.kept);
    if (cut.kept) memcpy((void*)begin, late.data(), cut.kept * sizeof(Entry));
    return true;
}

inline void PutBack(uint64_t begin, const Cut& cut) {
    if (!cut.saved.empty()) memcpy((void*)begin, cut.saved.data(), cut.saved.size() * sizeof(Entry));
}

}  // namespace qvfr::latequeue
