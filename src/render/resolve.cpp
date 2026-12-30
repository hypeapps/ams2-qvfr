#include "resolve.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <optional>
#include <vector>


namespace qvfr::resolve {

namespace {

struct Def {
    const char* name;
    Kind kind;
    Module module;
    const char* desc;
};
const Def kDefs[] = {
#define QVFR_RESOLVE_ITEM(id, kind, module, desc) {#id, Kind::kind, Module::module, desc},
#include "resolve_items.inc"
#undef QVFR_RESOLVE_ITEM
};
static_assert(std::size(kDefs) == kCount);

std::string Format(const char* fmt, va_list ap) {
    char buf[512];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    return buf;
}

std::string Fmt(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::string s = Format(fmt, ap);
    va_end(ap);
    return s;
}

struct Range {
    uint32_t begin = 0, end = 0;
    bool Contains(uint64_t rva) const { return rva >= begin && rva < end; }
};

// ---------------------------------------------------------------- patterns

// "48 8B 89 [d32] ?? E8 [rip]": hex bytes, ?? = any byte, [d8] / [d32] = a captured displacement or immediate,
// [rip] = a captured rel32 turned into the RVA it points to (the instruction ends right after it), [rip+N] = the same
// for an instruction with N more bytes after the rel32 (e.g. an imm8).
struct Pattern {
    enum CapType : uint8_t { D8, D32, Rip };
    struct Cap {
        uint32_t off;
        CapType type;
        uint8_t extra;
    };
    std::vector<uint8_t> bytes, mask;
    std::vector<Cap> caps;
    size_t runOff = 0, runLen = 0;  // the longest run of fixed bytes: what the search looks for
    bool ok = false;

    explicit Pattern(const char* text) {
        for (const char* p = text; *p;) {
            if (*p == ' ') {
                ++p;
                continue;
            }
            if (*p == '[') {
                const char* e = strchr(p, ']');
                if (!e) return;
                std::string tok(p + 1, e);
                p = e + 1;
                Cap c{(uint32_t)bytes.size(), D8, 0};
                size_t n = 0;
                if (tok == "d8") {
                    n = 1;
                } else if (tok == "d32") {
                    c.type = D32;
                    n = 4;
                } else if (tok.rfind("rip", 0) == 0) {
                    c.type = Rip;
                    n = 4;
                    if (tok.size() > 3) c.extra = (uint8_t)atoi(tok.c_str() + 4);
                } else {
                    return;
                }
                caps.push_back(c);
                bytes.insert(bytes.end(), n, 0);
                mask.insert(mask.end(), n, 0);
                continue;
            }
            if (p[0] == '?' && p[1] == '?') {
                bytes.push_back(0);
                mask.push_back(0);
            } else {
                char hex[3] = {p[0], p[1], 0};
                char* end = nullptr;
                unsigned long v = strtoul(hex, &end, 16);
                if (end != hex + 2) return;
                bytes.push_back((uint8_t)v);
                mask.push_back(1);
            }
            p += 2;
        }
        for (size_t i = 0; i < bytes.size();) {
            if (!mask[i]) {
                ++i;
                continue;
            }
            size_t j = i;
            while (j < bytes.size() && mask[j]) ++j;
            if (j - i > runLen) runOff = i, runLen = j - i;
            i = j;
        }
        ok = runLen > 0;
    }
};

struct Match {
    uint32_t at = 0;
    uint64_t cap[6] = {};
};

// ---------------------------------------------------------------- image access

class Pe {
public:
    const uint8_t* d = nullptr;
    size_t n = 0;
    uint64_t pb = 0;
    Range text, rdata;
    const RUNTIME_FUNCTION* pdata = nullptr;
    size_t pcount = 0;

    std::string Open(const Image& img) {
        d = img.data;
        n = img.size;
        pb = img.pointerBase;
        if (!d || n < 0x400) return "no image";
        auto dos = (const IMAGE_DOS_HEADER*)d;
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || (size_t)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) > n)
            return "no DOS header";
        auto nt = (const IMAGE_NT_HEADERS64*)(d + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
            return "not a PE32+ image";
        auto sec = IMAGE_FIRST_SECTION(nt);
        for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
            char name[9] = {};
            memcpy(name, sec[i].Name, 8);
            Range r{sec[i].VirtualAddress, sec[i].VirtualAddress + std::max(sec[i].Misc.VirtualSize, sec[i].SizeOfRawData)};
            if (r.end > n) r.end = (uint32_t)n;
            if (!strcmp(name, ".text")) text = r;
            if (!strcmp(name, ".rdata")) rdata = r;
        }
        const auto& ex = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        if (ex.VirtualAddress && (size_t)ex.VirtualAddress + ex.Size <= n) {
            pdata = (const RUNTIME_FUNCTION*)(d + ex.VirtualAddress);
            pcount = ex.Size / sizeof(RUNTIME_FUNCTION);
        }
        if (!text.end || !rdata.end || !pcount) return "no .text, .rdata or exception directory";
        return {};
    }

    bool In(uint64_t rva, size_t len) const { return rva + len <= n && rva + len >= rva; }
    template <class T>
    bool Read(uint64_t rva, T& out) const {
        if (!In(rva, sizeof(T))) return false;
        memcpy(&out, d + rva, sizeof(T));
        return true;
    }

    // The function entry that holds rva (null for code without unwind data, e.g. leaf functions).
    const RUNTIME_FUNCTION* Entry(uint64_t rva) const {
        size_t lo = 0, hi = pcount;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (pdata[mid].BeginAddress <= rva) lo = mid + 1;
            else hi = mid;
        }
        if (!lo) return nullptr;
        const RUNTIME_FUNCTION* e = &pdata[lo - 1];
        return rva < e->EndAddress ? e : nullptr;
    }

    // Follows chained unwind info to the function's main entry.
    const RUNTIME_FUNCTION* Primary(const RUNTIME_FUNCTION* e) const {
        for (int i = 0; e && i < 32; ++i) {
            uint8_t head[4];
            if (!In(e->UnwindData, 4)) return e;
            memcpy(head, d + e->UnwindData, 4);
            if (!((head[0] >> 3) & UNW_FLAG_CHAININFO)) return e;
            uint64_t at = e->UnwindData + 4 + ((head[2] + 1u) & ~1u) * 2u;
            if (!In(at, sizeof(RUNTIME_FUNCTION))) return e;
            const RUNTIME_FUNCTION* next = (const RUNTIME_FUNCTION*)(d + at);
            const RUNTIME_FUNCTION* found = Entry(next->BeginAddress);
            if (!found || found == e) return e;
            e = found;
        }
        return e;
    }

    uint32_t FuncStart(uint64_t rva) const {
        const RUNTIME_FUNCTION* e = Primary(Entry(rva));
        return e ? e->BeginAddress : 0;
    }

    // All code ranges of the function that starts at fn: its main entry and the chained parts.
    std::vector<Range> Scope(uint32_t fn) const {
        std::vector<Range> out;
        const RUNTIME_FUNCTION* e = Entry(fn);
        if (!e || e->BeginAddress != fn) return out;
        out.push_back({e->BeginAddress, e->EndAddress});
        BuildChains();
        auto it = std::lower_bound(chains_.begin(), chains_.end(), std::make_pair(fn, Range{}),
                                   [](const auto& a, const auto& b) { return a.first < b.first; });
        for (; it != chains_.end() && it->first == fn; ++it) out.push_back(it->second);
        return out;
    }

    std::vector<Match> Find(const Pattern& p, const std::vector<Range>& scope, size_t limit = 64) const {
        std::vector<Match> out;
        if (!p.ok) return out;
        // memchr for the pattern's rarest fixed byte in .text, then the whole pattern there.
        BuildHistogram();
        size_t key = p.runOff;
        for (size_t i = 0; i < p.bytes.size(); ++i)
            if (p.mask[i] && hist_[p.bytes[i]] < hist_[p.bytes[key]]) key = i;
        const int kb = p.bytes[key];
        for (const Range& r : scope) {
            if (r.end <= r.begin || r.end - r.begin < p.bytes.size()) continue;
            const uint8_t* lo = d + r.begin + key;
            const uint8_t* hi = d + r.end - (p.bytes.size() - key) + 1;
            for (const uint8_t* s = lo; s < hi; ++s) {
                s = (const uint8_t*)memchr(s, kb, hi - s);
                if (!s) break;
                const uint8_t* at = s - key;
                bool same = true;
                for (size_t i = 0; i < p.bytes.size() && same; ++i)
                    if (p.mask[i] && at[i] != p.bytes[i]) same = false;
                if (!same) continue;
                Match m;
                m.at = (uint32_t)(at - d);
                for (size_t c = 0; c < p.caps.size() && c < std::size(m.cap); ++c) {
                    const Pattern::Cap& cap = p.caps[c];
                    if (cap.type == Pattern::D8) {
                        m.cap[c] = at[cap.off];
                    } else {
                        uint32_t v;
                        memcpy(&v, at + cap.off, 4);
                        if (cap.type == Pattern::D32) m.cap[c] = v;
                        else m.cap[c] = (uint64_t)(m.at + cap.off + 4 + cap.extra) + (int64_t)(int32_t)v;
                    }
                }
                out.push_back(m);
                if (out.size() >= limit) return out;
            }
        }
        return out;
    }

    // Length of the longest prefix of p found anywhere in the scope (for the log when nothing matches).
    size_t LongestPrefix(const Pattern& p, const std::vector<Range>& scope) const {
        size_t best = 0;
        if (p.bytes.empty() || !p.mask[0]) return 0;
        for (const Range& r : scope) {
            for (uint64_t a = r.begin; a + p.bytes.size() <= r.end; ++a) {
                const uint8_t* s = d + a;
                if (s[0] != p.bytes[0]) continue;
                size_t i = 1;
                while (i < p.bytes.size() && (!p.mask[i] || s[i] == p.bytes[i])) ++i;
                best = std::max(best, i);
            }
        }
        return best;
    }

    // Function pointer slot of a vtable, as an RVA inside .text (0 when it is not one).
    uint32_t Slot(uint64_t vt, uint32_t off) const {
        uint64_t v = 0;
        if (!Read(vt + off, v) || v < pb) return 0;
        uint64_t rva = v - pb;
        return text.Contains(rva) ? (uint32_t)rva : 0;
    }

    // 8-byte aligned pointers to rva in .rdata (vtable slots).
    std::vector<uint32_t> PtrRefs(uint64_t rva) const {
        std::vector<uint32_t> out;
        const uint64_t want = pb + rva;
        for (uint64_t a = (rdata.begin + 7) & ~7ull; a + 8 <= rdata.end; a += 8) {
            uint64_t v;
            memcpy(&v, d + a, 8);
            if (v == want) out.push_back((uint32_t)a);
        }
        return out;
    }

    // `lea r64, [rip+disp32]` sites that point at rva.
    std::vector<uint32_t> LeaRefs(uint64_t rva) const {
        BuildLeas();
        std::vector<uint32_t> out;
        auto it = std::lower_bound(leas_.begin(), leas_.end(), std::make_pair((uint32_t)rva, 0u));
        for (; it != leas_.end() && it->first == rva; ++it) out.push_back(it->second);
        return out;
    }

    // Direct call targets of a function: every E8 rel32 (E9 too with withJumps) in its code ranges that lands on a
    // function start. A byte scan, not a decode (the engine's AVX code is beyond a small decoder); a stray E8 inside
    // another instruction only adds a target that callers never ask about.
    std::vector<uint32_t> Calls(uint32_t fn, bool withJumps = false) const {
        std::vector<uint32_t> out;
        for (const Range& r : Scope(fn)) {
            for (uint64_t a = r.begin; a + 5 <= r.end; ++a) {
                const uint8_t op = d[a];
                if (op != 0xE8 && !(withJumps && op == 0xE9)) continue;
                int32_t rel;
                memcpy(&rel, d + a + 1, 4);
                const uint64_t t = a + 5 + (int64_t)rel;
                if (!text.Contains(t)) continue;
                const RUNTIME_FUNCTION* e = Entry(t);
                if ((e && e->BeginAddress == t) || (!e && t > 0 && d[t - 1] == 0xCC))
                    out.push_back((uint32_t)t);
            }
        }
        return out;
    }

    // Functions that call a function (`call rel32`).
    std::vector<uint32_t> Callers(uint32_t fn) const {
        std::vector<uint32_t> out;
        for (uint64_t a = text.begin; a + 5 <= text.end; ++a) {
            if (d[a] != 0xE8) continue;
            int32_t rel;
            memcpy(&rel, d + a + 1, 4);
            if (a + 5 + (int64_t)rel != fn) continue;
            const uint32_t f = FuncStart(a);
            if (f && std::find(out.begin(), out.end(), f) == out.end()) out.push_back(f);
        }
        return out;
    }

    // Function starts that a function takes the address of (`lea r64, [rip+disp32]`).
    std::vector<uint32_t> LeaTargets(uint32_t fn) const {
        std::vector<uint32_t> out;
        for (const Range& r : Scope(fn)) {
            for (uint64_t a = r.begin; a + 7 <= r.end; ++a) {
                const uint8_t* c = d + a;
                if ((c[0] & 0xFA) != 0x48 || c[1] != 0x8D || (c[2] & 0xC7) != 0x05) continue;
                int32_t disp;
                memcpy(&disp, c + 3, 4);
                const uint64_t t = a + 7 + (int64_t)disp;
                const RUNTIME_FUNCTION* e = text.Contains(t) ? Entry(t) : nullptr;
                if (e && e->BeginAddress == t) out.push_back((uint32_t)t);
            }
        }
        return out;
    }

    // Vtables of engine classes with the given name: the class name function `lea rax, [rip+name]; ret` sits in vtable
    // slot +0x30.
    std::vector<uint32_t> ClassVtables(const char* name) const {
        std::vector<uint32_t> out;
        const size_t len = strlen(name) + 1;
        const uint8_t* lo = d + rdata.begin;
        const uint8_t* hi = d + rdata.end;
        const uint8_t* key = (const uint8_t*)name;
        for (const uint8_t* s = lo; s < hi;) {
            s = std::search(s, hi, std::boyer_moore_horspool_searcher(key, key + len));
            if (s >= hi) break;
            if (s > lo && s[-1] == 0) {
                for (uint32_t site : LeaRefs(s - d)) {
                    const uint8_t* c = d + site;
                    if (c[0] != 0x48 || c[1] != 0x8D || c[2] != 0x05 || c[7] != 0xC3) continue;
                    for (uint32_t p : PtrRefs(site)) out.push_back(p - 0x30);
                }
            }
            ++s;
        }
        return out;
    }

private:
    mutable std::vector<std::pair<uint32_t, uint32_t>> leas_;  // target, site
    mutable bool leasBuilt_ = false;
    mutable uint32_t hist_[256] = {};  // byte counts in .text: Find looks for the rarest byte of a pattern
    mutable bool histBuilt_ = false;
    mutable std::vector<std::pair<uint32_t, Range>> chains_;  // main entry begin, chained part
    mutable bool chainsBuilt_ = false;

    void BuildLeas() const {
        if (leasBuilt_) return;
        leasBuilt_ = true;
        leas_.reserve(1 << 20);
        const uint8_t* lo = d + text.begin + 1;
        const uint8_t* hi = d + text.end - 6;
        for (const uint8_t* s = lo; s < hi; ++s) {
            s = (const uint8_t*)memchr(s, 0x8D, hi - s);
            if (!s) break;
            if ((s[-1] & 0xFA) != 0x48 || (s[1] & 0xC7) != 0x05) continue;
            int32_t disp;
            memcpy(&disp, s + 2, 4);
            const uint64_t a = (s - 1) - d;
            leas_.push_back({(uint32_t)(a + 7 + disp), (uint32_t)a});
        }
        std::sort(leas_.begin(), leas_.end());
    }

    void BuildHistogram() const {
        if (histBuilt_) return;
        histBuilt_ = true;
        for (uint64_t a = text.begin; a < text.end; ++a) ++hist_[d[a]];
    }

    void BuildChains() const {
        if (chainsBuilt_) return;
        chainsBuilt_ = true;
        for (size_t i = 0; i < pcount; ++i) {
            const RUNTIME_FUNCTION* p = Primary(&pdata[i]);
            if (p && p != &pdata[i]) chains_.push_back({p->BeginAddress, {pdata[i].BeginAddress, pdata[i].EndAddress}});
        }
        std::sort(chains_.begin(), chains_.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    }
};

// ---------------------------------------------------------------- the run

class Runner {
public:
    Runner(const Pe& pe, Result& r, const std::vector<Id>& fail)
        : pe_(pe), r_(r), fail_(fail), last_(std::chrono::steady_clock::now()) {}

    bool Forced(Id id) {
        if (std::find(fail_.begin(), fail_.end(), id) == fail_.end()) return false;
        Fail(id, Status::Missing, 0, "", "failed on purpose ([debug] resolve_fail)");
        return true;
    }

    void Stamp(Item& it) {
        const auto now = std::chrono::steady_clock::now();
        it.ms = std::chrono::duration<double, std::milli>(now - last_).count();
        last_ = now;
    }

    Item& At(Id id) { return r_.items[(int)id]; }
    bool Ok(Id id) const { return r_.items[(int)id].status == Status::Ok; }
    uint64_t Get(Id id) const { return r_.items[(int)id].value; }

    void Set(Id id, uint64_t v, uint32_t hits, const std::string& how) {
        if (Forced(id)) return;
        Item& it = At(id);
        Stamp(it);
        it.status = Status::Ok;
        it.value = v;
        it.hits = hits;
        it.how = how;
    }
    void Fail(Id id, Status s, uint32_t hits, const std::string& how, const std::string& note) {
        Item& it = At(id);
        Stamp(it);
        it.status = s;
        it.hits = hits;
        it.how = how;
        it.note = note;
    }
    void Note(Id id, const std::string& s) {
        Item& it = At(id);
        if (!it.note.empty()) it.note += "; ";
        it.note += s;
    }
    // K: a second way to the same value; a disagreement fails the item, a missing second way is only noted.
    void Agree(Id id, bool found, uint64_t other, const char* what) {
        if (!Ok(id)) return;
        if (!found) {
            Note(id, Fmt("%s: not found, not compared", what));
        } else if (other != Get(id)) {
            At(id).status = Status::Mismatch;
            Note(id, Fmt("%s gives 0x%llX", what, (unsigned long long)other));
        }
    }
    void Require(Id id, bool ok, const std::string& what) {
        if (!Ok(id) || ok) return;
        At(id).status = Status::Mismatch;
        Note(id, what);
    }
    bool Needs(Id id, std::initializer_list<Id> deps) {
        for (Id dep : deps) {
            if (!Ok(dep)) {
                Fail(id, Status::Blocked, 0, "", Fmt("needs %s", kDefs[(int)dep].name));
                return false;
            }
        }
        return true;
    }

    std::vector<Range> Text() const { return {pe_.text}; }
    std::vector<Range> In(Id fn) const { return pe_.Scope((uint32_t)Get(fn)); }

    // Pattern search with the rule "exactly one hit". Returns the hit or nullopt after marking the item.
    bool One(Id id, const char* pattern, const std::vector<Range>& scope, Match& out, const char* how = nullptr) {
        if (Forced(id)) return false;
        Pattern p(pattern);
        std::string h = how ? how : "pattern";
        if (!p.ok) {
            Fail(id, Status::Missing, 0, h, "bad pattern");
            return false;
        }
        std::vector<Match> m = pe_.Find(p, scope, 8);
        if (m.size() == 1) {
            out = m[0];
            return true;
        }
        if (m.empty()) {
            Fail(id, Status::Missing, 0, h,
                 Fmt("no match; longest matching prefix %zu of %zu bytes", pe_.LongestPrefix(p, scope), p.bytes.size()));
        } else {
            std::string at;
            for (size_t i = 0; i < m.size() && i < 4; ++i) at += Fmt("%s0x%X", i ? ", " : "", m[i].at);
            Fail(id, Status::Ambiguous, (uint32_t)m.size(), h, Fmt("%zu matches (%s)", m.size(), at.c_str()));
        }
        return false;
    }

    // The hit of a pattern that has exactly one in the scope, without marking an item: a second way to a value.
    std::optional<Match> Only(const char* pattern, const std::vector<Range>& scope) const {
        const std::vector<Match> m = pe_.Find(Pattern(pattern), scope, 2);
        return m.size() == 1 ? std::optional<Match>(m[0]) : std::nullopt;
    }

    // Two ways to one value: both must agree when both are found, one is enough.
    void Either(Id id, std::optional<uint64_t> a, const char* howA, std::optional<uint64_t> b, const char* howB) {
        if (Forced(id)) return;
        if (!a && !b) {
            Fail(id, Status::Missing, 0, howA, Fmt("not found; %s: not found", howB));
            return;
        }
        Set(id, a ? *a : *b, 1, a ? howA : howB);
        if (a) Agree(id, b.has_value(), b.value_or(0), howB);
        else Note(id, Fmt("%s: not found, not compared", howA));
    }

    // Matches a pattern at a known address (K for values found another way).
    bool MatchesAt(uint64_t rva, const char* pattern) const {
        Pattern p(pattern);
        if (!p.ok || !pe_.In(rva, p.bytes.size())) return false;
        for (size_t i = 0; i < p.bytes.size(); ++i)
            if (p.mask[i] && pe_.d[rva + i] != p.bytes[i]) return false;
        return true;
    }
    void PatternAt(Id id, const char* pattern) {
        if (Ok(id) && !MatchesAt(Get(id), pattern)) Note(id, "the byte pattern of the reference build differs here");
    }

    void ClassVtable(Id id, const char* name) {
        std::vector<uint32_t> v = pe_.ClassVtables(name);
        std::string how = Fmt("class name \"%s\"", name);
        if (v.size() == 1) Set(id, v[0], 1, how);
        else Fail(id, v.empty() ? Status::Missing : Status::Ambiguous, (uint32_t)v.size(), how,
                  v.empty() ? "no class name function" : Fmt("%zu vtables", v.size()));
    }

    void SlotOf(Id id, Id vt, uint32_t off) {
        if (!Needs(id, {vt})) return;
        uint32_t f = pe_.Slot(Get(vt), off);
        std::string how = Fmt("%s +0x%X", kDefs[(int)vt].name, off);
        if (f) Set(id, f, 1, how);
        else Fail(id, Status::Missing, 0, how, "slot is not a code pointer");
    }

    // The constructor: a function that stores the vtable, not the destructor (slot 0 or what slot 0 calls).
    void Ctor(Id id, Id vt) {
        if (!Needs(id, {vt})) return;
        std::vector<uint32_t> fns;
        for (uint32_t site : pe_.LeaRefs(Get(vt))) {
            uint32_t f = pe_.FuncStart(site);
            if (f && std::find(fns.begin(), fns.end(), f) == fns.end()) fns.push_back(f);
        }
        const uint32_t hits = (uint32_t)fns.size();
        if (uint32_t del = pe_.Slot(Get(vt), 0)) {
            std::vector<uint32_t> drop = pe_.Calls(del, true);
            drop.push_back(del);
            std::erase_if(fns, [&](uint32_t f) { return std::find(drop.begin(), drop.end(), f) != drop.end(); });
        }
        std::string how = Fmt("stores %s", kDefs[(int)vt].name);
        if (fns.size() == 1) Set(id, fns[0], hits, how);
        else Fail(id, fns.empty() ? Status::Missing : Status::Ambiguous, hits, how,
                  Fmt("%zu functions besides the destructor", fns.size()));
    }

    // Several candidates the file cannot tell apart: the proxy picks one in the game (e.g. the vtable of a live object).
    void Candidates(Id id, const std::vector<uint64_t>& c, const std::string& how) {
        std::vector<uint64_t> u = c;
        std::sort(u.begin(), u.end());
        u.erase(std::unique(u.begin(), u.end()), u.end());
        if (u.size() == 1) {
            Set(id, u[0], (uint32_t)c.size(), how);
            return;
        }
        if (u.empty()) {
            Fail(id, Status::Missing, 0, how, "no candidate");
            return;
        }
        if (Forced(id)) return;
        Item& it = At(id);
        Stamp(it);
        it.status = Status::Runtime;
        it.hits = (uint32_t)c.size();
        it.how = how;
        it.candidates = u;
        std::string s;
        for (uint64_t v : u) s += Fmt("%s0x%llX", s.empty() ? "" : ", ", (unsigned long long)v);
        it.note = Fmt("%zu candidates (%s), picked in the game", u.size(), s.c_str());
    }

    // The vtable that has fn in slot off.
    void VtableOf(Id id, Id fn, uint32_t off) {
        if (!Needs(id, {fn})) return;
        std::vector<uint32_t> p = pe_.PtrRefs(Get(fn));
        std::string how = Fmt("pointer to %s at +0x%X", kDefs[(int)fn].name, off);
        if (p.size() == 1) Set(id, p[0] - off, 1, how);
        else Fail(id, p.empty() ? Status::Missing : Status::Ambiguous, (uint32_t)p.size(), how,
                  Fmt("%zu pointers in .rdata", p.size()));
    }

    // A `call rel32` to target that starts in the len bytes from rva.
    bool CallsWithin(uint64_t rva, uint32_t len, uint64_t target) const {
        for (uint64_t a = rva; a < rva + len; ++a) {
            int32_t rel = 0;
            if (MatchesAt(a, "E8") && pe_.Read(a + 1, rel) && a + 5 + (int64_t)rel == target) return true;
        }
        return false;
    }
    bool SameFunc(uint64_t a, uint64_t fn) const { return pe_.FuncStart(a) == fn; }
    bool Calls(uint64_t fn, uint64_t target) const {
        std::vector<uint32_t> c = pe_.Calls((uint32_t)fn, true);
        return std::find(c.begin(), c.end(), (uint32_t)target) != c.end();
    }

    const Pe& pe_;
    Result& r_;
    const std::vector<Id>& fail_;
    std::chrono::steady_clock::time_point last_;
};

void Spec(Runner& R) {
    using enum Id;
    Match m;

    // Task classes by name. Execute, the leaf 'is group' and Finish come from the vtable slots.
    R.ClassVtable(VtBeginEye, "CBeginEye");
    R.ClassVtable(VtEndEye, "CEndEye");
    R.SlotOf(BeginEyeExecute, VtBeginEye, 0x48);
    R.SlotOf(EndEyeExecute, VtEndEye, 0x48);
    R.PatternAt(BeginEyeExecute, "48 89 5C 24 08 57 48 83 EC 20 48 8B D9 48 8B 89 ?? ?? ?? ?? 8B 83");
    R.PatternAt(EndEyeExecute, "40 53 41 57 48 83 EC 58 4C 8B F9 E8");
    R.SlotOf(LeafIsGroup, VtBeginEye, 0x28);
    R.SlotOf(TaskFinish, VtBeginEye, 0x38);
    if (R.Ok(VtEndEye)) {
        R.Agree(LeafIsGroup, true, R.pe_.Slot(R.Get(VtEndEye), 0x28), "CEndEye +0x28");
        R.Agree(TaskFinish, true, R.pe_.Slot(R.Get(VtEndEye), 0x38), "CEndEye +0x38");
    }
    if (R.Ok(LeafIsGroup)) R.Require(LeafIsGroup, R.MatchesAt(R.Get(LeafIsGroup), "32 C0 C3"), "not xor al, al; ret");
    R.Ctor(BeginEyeCtor, VtBeginEye);
    R.Ctor(EndEyeCtor, VtEndEye);
    if (R.Needs(TaskCtx, {BeginEyeExecute}) &&
        R.One(TaskCtx, "48 8B 89 [d32] 8B 83 [d32]", R.In(BeginEyeExecute), m, "operand in CBeginEye Execute")) {
        R.Set(TaskCtx, m.cap[0], 1, "operand in CBeginEye Execute");
        R.Set(TaskView, m.cap[1], 1, "operand in CBeginEye Execute");
    } else {
        R.Fail(TaskView, Status::Blocked, 0, "", "needs TaskCtx");
    }
    if (R.Needs(CtxRt, {BeginEyeExecute}) &&
        R.One(CtxRt, "4D 8B 84 C0 [d32] 41 FF 92 F0 05 00 00", R.In(BeginEyeExecute), m, "operand in CBeginEye Execute"))
        R.Set(CtxRt, m.cap[0], 1, "operand in CBeginEye Execute");

    R.ClassVtable(VtBonnet, "CCaptureBonnetReflection");
    R.Ctor(BonnetReflectionCtor, VtBonnet);
    R.SlotOf(BonnetReflectionExecute, VtBonnet, 0x48);
    R.ClassVtable(VtHdr, "CHDRProcessing");
    R.SlotOf(HdrExecute, VtHdr, 0x48);
    R.ClassVtable(VtEndFrame, "CEndFrame");
    R.Ctor(EndFrameCtor, VtEndFrame);
    R.SlotOf(EndFrameExecute, VtEndFrame, 0x48);

    // The VR builder and its eye loop (the 4-byte patch).
    if (R.One(BuilderGroupStore, "4C 89 6C C4 [d8] E8 ?? ?? ?? ?? 48 8B 54 24 ?? 49 8B CD E8 ?? ?? ?? ?? 85 DB",
              R.Text(), m)) {
        R.Set(BuilderGroupStore, m.at, 1, "pattern");
        R.Set(BuilderGroupDisp, m.cap[0], 1, "operand of BuilderGroupStore");
        uint32_t b = R.pe_.FuncStart(m.at);
        if (b) R.Set(BuilderOculusRift, b, 1, "function of BuilderGroupStore");
        else R.Fail(BuilderOculusRift, Status::Missing, 0, "function of BuilderGroupStore", "no unwind entry");
    } else {
        R.Fail(BuilderGroupDisp, Status::Blocked, 0, "", "needs BuilderGroupStore");
        R.Fail(BuilderOculusRift, Status::Blocked, 0, "", "needs BuilderGroupStore");
    }
    R.PatternAt(BuilderOculusRift, "48 89 4C 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8D AC 24");
    if (R.Needs(BuilderGroupLoad, {BuilderOculusRift}) &&
        R.One(BuilderGroupLoad, "48 8B 54 C4 [d8] E8 ?? ?? ?? ?? 65 48 8B 04 25 58 00 00 00 FF C3",
              R.In(BuilderOculusRift), m)) {
        R.Set(BuilderGroupLoad, m.at, 1, "pattern in the builder");
        if (R.Ok(BuilderGroupDisp)) R.Require(BuilderGroupLoad, m.cap[0] == R.Get(BuilderGroupDisp), "other disp8");
    }
    if (R.Needs(BuilderLoopCmp, {BuilderOculusRift}) &&
        R.One(BuilderLoopCmp, "83 FE [d8] 0F 82 ?? ?? ?? ?? E8 ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8B 88",
              R.In(BuilderOculusRift), m)) {
        R.Set(BuilderLoopCmp, m.at, 1, "pattern in the builder");
        R.Set(BuilderLoopEnd, m.cap[0], 1, "operand of BuilderLoopCmp");
    } else {
        R.Fail(BuilderLoopEnd, Status::Blocked, 0, "", "needs BuilderLoopCmp");
    }

    // Task graph functions; the builder calls each of them.
    if (R.One(TaskGroupCtor,
              "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 56 41 57 48 83 EC 20 48 8D 05 ?? ?? ?? ?? 45 33 FF "
              "48 89 01 48 8B EA",
              R.Text(), m))
        R.Set(TaskGroupCtor, m.at, 1, "pattern");
    if (R.Needs(TaskGroupAddTask, {BuilderOculusRift})) {
        // Several functions share this shape; the one the builder calls.
        const char* how = "pattern, called by the builder";
        std::vector<Match> v = R.pe_.Find(
            Pattern("48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8D 99 ?? ?? 00 00 48 8B FA"), R.Text(), 32);
        std::vector<uint32_t> called;
        for (const Match& c : v)
            if (R.Calls(R.Get(BuilderOculusRift), c.at)) called.push_back(c.at);
        if (called.size() == 1) R.Set(TaskGroupAddTask, called[0], (uint32_t)v.size(), how);
        else R.Fail(TaskGroupAddTask, called.empty() ? Status::Missing : Status::Ambiguous, (uint32_t)v.size(), how,
                    Fmt("%zu matches, %zu called by the builder", v.size(), called.size()));
    }
    if (R.One(TaskAddDependency, "48 85 D2 0F 84 ?? ?? ?? ?? 44 8B 99 ?? ?? 00 00 4C 8D 91 ?? ?? 00 00 45 33 C0",
              R.Text(), m))
        R.Set(TaskAddDependency, m.at, 1, "pattern");
    if (R.Ok(BuilderOculusRift)) {
        for (Id id : {TaskGroupCtor, TaskGroupAddTask, TaskAddDependency})
            if (R.Ok(id)) R.Require(id, R.Calls(R.Get(BuilderOculusRift), R.Get(id)), "the builder does not call it");
    }
    // The loop that makes postmain depend on every group: by its code, and as the builder's only `lea r64, [rsp+disp8]`
    // of the group array with a call of 'add dependency' soon after (the compiler may pad or reorder the loop).
    if (R.Needs(BuilderPostmainArray, {BuilderOculusRift, BuilderGroupDisp})) {
        const uint64_t disp = R.Get(BuilderGroupDisp);
        std::optional<uint64_t> loop, lea;
        if (auto c = R.Only("48 8D 5C 24 [d8] 44 8B F1 48 8B 13 48 8B CE E8 ?? ?? ?? ?? 48 8D 5B 08 49 83 EE 01",
                            R.In(BuilderOculusRift)))
            loop = c->at;
        std::vector<Match> v = R.pe_.Find(Pattern("8D ?? 24 [d8]"), R.In(BuilderOculusRift), 4096);
        std::erase_if(v, [&](const Match& c) {
            const uint8_t rex = R.pe_.d[c.at - 1], modrm = R.pe_.d[c.at + 1];
            return (rex & 0xFB) != 0x48 || (modrm & 0xC7) != 0x44 || c.cap[0] != disp;
        });
        if (v.size() == 1 && R.Ok(TaskAddDependency) &&
            R.CallsWithin(v[0].at, 0x30, R.Get(TaskAddDependency)))
            lea = v[0].at - 1;
        R.Either(BuilderPostmainArray, loop, "pattern in the builder", lea, "the builder's lea of the group array");
        if (R.Ok(BuilderPostmainArray))
            R.Require(BuilderPostmainArray, R.pe_.d[R.Get(BuilderPostmainArray) + 4] == disp, "other disp8");
    }

    // The builder passes the view camera functor to a task.
    if (R.Needs(ViewCameraFunctor, {BuilderOculusRift})) {
        // The functor stored alone; another task gets two functors (a second lea right after).
        const char* how = "lea in the builder";
        std::vector<Match> v = R.pe_.Find(Pattern("48 85 C0 74 ?? 48 8D 0D [rip] 89 7C 24 ?? 48 89 4C 24 ??"),
                                          R.In(BuilderOculusRift), 8);
        const size_t hits = v.size();
        std::erase_if(v, [&](const Match& c) { return R.MatchesAt(c.at + 21, "48 8D 0D"); });
        if (v.size() == 1) {
            R.Set(ViewCameraFunctor, v[0].cap[0], (uint32_t)hits, how);
            R.Require(ViewCameraFunctor, R.pe_.FuncStart(v[0].cap[0]) == v[0].cap[0], "not a function start");
        } else {
            R.Fail(ViewCameraFunctor, v.empty() ? Status::Missing : Status::Ambiguous, (uint32_t)hits, how,
                   Fmt("%zu single functors", v.size()));
        }
    }
    if (R.One(ProjectionBuilder, "40 53 48 81 EC B0 00 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 A0 00 00 00",
              R.Text(), m))
        R.Set(ProjectionBuilder, m.at, 1, "pattern");

    // Eye data of the VR device in the deferred light constants: gives the app getter and the eye data layout.
    if (R.One(EyeDataRead,
              "E8 [rip] 8B 48 [d8] 83 F9 05 74 ?? 83 C1 F9 83 F9 02 0F 87 ?? ?? ?? ?? 48 8B 90 [d32] 48 85 D2 0F 84 ?? ?? "
              "?? ?? 8D 43 FF 48 63 C8 48 69 C1 [d32] 48 8D 4D ?? 48 05 [d32]",
              R.Text(), m)) {
        const std::string how = "operand at EyeDataRead";
        R.Set(EyeDataRead, m.at + 41, 1, "pattern");
        R.Set(AppGetter, m.cap[0], 1, "call at EyeDataRead");
        R.Set(AppMode, m.cap[1], 1, how);
        R.Set(AppVrDevice, m.cap[2], 1, how);
        R.Set(EyeDataStride, m.cap[3], 1, how);
        R.Set(EyeDataBase, m.cap[4], 1, how);
    } else {
        for (Id id : {AppGetter, AppMode, AppVrDevice, EyeDataStride, EyeDataBase})
            R.Fail(id, Status::Blocked, 0, "", "needs EyeDataRead");
    }
    if (R.Needs(AppObject, {AppGetter}) &&
        R.One(AppObject, "48 8D 05 [rip] 48 83 C4 28 C3", R.In(AppGetter), m, "lea in the app getter"))
        R.Set(AppObject, m.cap[0], 1, "lea in the app getter");

    // Task executor: the two Execute calls the proxy redirects.
    if (R.One(ExecCallA,
              "48 8B CB FF 50 [d8] 44 38 A3 [d32] 74 ?? 8B 43 10 83 F8 02 75 ?? B8 01 00 00 00", R.Text(), m)) {
        R.Set(ExecCallA, m.at, 1, "pattern");
        R.Require(ExecCallA, m.cap[0] == 0x48, "the call is not through vtable +0x48");
        R.Set(ExecGroupResult, m.cap[1], 1, "operand at ExecCallA");
    } else {
        R.Fail(ExecGroupResult, Status::Blocked, 0, "", "needs ExecCallA");
    }
    if (R.One(ExecCallB, "48 8B CB FF 50 48 8B 43 10 83 F8 02 75 ?? B8 01 00 00 00 F0 0F C1 47 20", R.Text(), m)) {
        R.Set(ExecCallB, m.at, 1, "pattern");
        if (R.Ok(ExecCallA))
            R.Require(ExecCallB, R.pe_.FuncStart(m.at) == R.pe_.FuncStart(R.Get(ExecCallA)), "not in ExecCallA's function");
    }

    // Camera and command buffer classes (no class names): the destructor-like functions that store them.
    {
        // Two camera classes have this destructor; the game picks: the proxy takes the one the view cameras have.
        std::vector<Match> v = R.pe_.Find(
            Pattern("40 53 48 83 EC 20 48 8B 91 60 04 00 00 48 8D 05 [rip] 48 89 01 48 8D 05 ?? ?? ?? ?? 48 89 41 70 48 8B D9"),
            R.Text(), 8);
        std::vector<uint64_t> c;
        for (const Match& x : v) c.push_back(x.cap[0]);
        R.Candidates(CamVtable, c, "stored by a camera destructor");
    }
    if (R.One(CmdBufVtable, "40 53 48 83 EC 20 33 D2 48 8D 05 [rip] 89 51 0C 48 8B D9 48 89 51 10 48 89 01", R.Text(), m)) {
        R.Set(CmdBufVtable, m.cap[0], 1, "stored by the command buffer ctor");
        if (uint32_t del = R.pe_.Slot(m.cap[0], 0)) {
            std::vector<uint32_t> refs = R.pe_.LeaRefs(m.cap[0]);
            bool own = std::any_of(refs.begin(), refs.end(), [&](uint32_t s) { return R.pe_.FuncStart(s) == del; });
            R.Require(CmdBufVtable, own, "slot 0 does not store this vtable");
        }
    }

    // Engine device: SetJitter (integer code, stable) gives the vtable; the other device functions are its slots.
    if (R.One(SetJitter, "8B 02 45 8B C8 42 89 84 C9 [d32] 8B 42 04 42 89 84 C9 [d32]", R.Text(), m)) {
        R.Set(SetJitter, m.at, 1, "pattern");
        R.Set(JitterOffset, m.cap[0], 1, "operand of SetJitter");
        R.Require(JitterOffset, m.cap[1] == m.cap[0] + 4, "second store is not +4");
    } else {
        R.Fail(JitterOffset, Status::Blocked, 0, "", "needs SetJitter");
    }
    R.VtableOf(DeviceVtable, SetJitter, 0x940);
    if (R.One(CreateTexture, "48 8B C4 48 89 48 08 55 53 41 54 41 55 48 8B EC 48 83 EC 68 80 7A 15 00", R.Text(), m))
        R.Set(CreateTexture, m.at, 1, "pattern");
    if (R.Ok(DeviceVtable)) {
        uint32_t s = R.pe_.Slot(R.Get(DeviceVtable), 0x828);
        R.Agree(CreateTexture, s != 0, s, "DeviceVtable +0x828");
    }
    R.SlotOf(CreateRenderTarget, DeviceVtable, 0x6a0);
    R.SlotOf(DeviceSubmit, DeviceVtable, 0x660);
    R.SlotOf(GetJitter, DeviceVtable, 0x2f8);
    // The bound render target's size per command context: the setter (index in r9d, floats in xmm1 and xmm2) stores both
    // and marks the context's constants dirty.
    if (R.Needs(DevRtSize, {DeviceVtable})) {
        const char* how = "operand of DeviceVtable +0x600";
        const uint32_t f = R.pe_.Slot(R.Get(DeviceVtable), 0x600);
        const std::vector<Range> scope = {{f, f ? f + 0x28 : 0}};
        auto c = R.Only("41 8B D1 48 69 C2 [d32] C5 FA 11 8C 08 [d32] C5 FA 11 94 08 [d32] C6 84 0A [d32] 01 C3", scope);
        if (!c) c = R.Only("41 8B D1 48 69 C2 [d32] F3 0F 11 8C 08 [d32] F3 0F 11 94 08 [d32] C6 84 0A [d32] 01 C3", scope);
        if (c) {
            R.Set(DevRtSize, c->cap[1], 1, how);
            R.Set(DevRtStride, c->cap[0], 1, how);
            R.Set(DevRtDirty, c->cap[3], 1, how);
            R.Require(DevRtSize, c->cap[2] == c->cap[1] + 4, "second store is not +4");
        } else {
            R.Fail(DevRtSize, Status::Missing, 0, how, "other code");
        }
    }
    for (Id id : {DevRtStride, DevRtDirty})
        if (!R.Ok(id)) R.Fail(id, Status::Blocked, 0, "", "needs DevRtSize");
    if (R.Needs(DevPost, {DeviceVtable})) {
        const uint32_t f = R.pe_.Slot(R.Get(DeviceVtable), 0x440);
        const std::vector<Range> scope = {{f, f ? f + 8 : 0}};
        if (R.One(DevPost, "48 8B 81 [d32] C3", scope, m, "operand of DeviceVtable +0x440"))
            R.Set(DevPost, m.cap[0], 1, "operand of DeviceVtable +0x440");
    }
    R.PatternAt(DeviceSubmit, "44 89 44 24 18 53 57 48 81 EC ?? ?? 00 00 48 8B DA 49 8B F9 8B 52 38 83 FA 03");
    if (R.Needs(DeviceTaa, {GetJitter}) &&
        R.One(DeviceTaa, "48 8B DA 48 8B 89 [d32]", {{(uint32_t)R.Get(GetJitter), (uint32_t)R.Get(GetJitter) + 0x20}}, m,
              "operand in GetJitter"))
        R.Set(DeviceTaa, m.cap[0], 1, "operand in GetJitter");

    // Texture and render target objects: their destructors store the vtables.
    if (R.One(TextureDtor, "40 53 41 57 48 83 EC 28 48 8D 05 [rip] 48 89 6C 24 48 48 89 01 45 33 FF", R.Text(), m)) {
        R.Set(TextureDtor, m.at, 1, "pattern");
        R.Set(TextureVtable, m.cap[0], 1, "lea in TextureDtor");
    } else {
        R.Fail(TextureVtable, Status::Blocked, 0, "", "needs TextureDtor");
    }
    if (R.One(RenderTargetDtor,
              "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 20 48 8D 05 [rip] 33 ED 48 89 01 48 8B D9 48 8D "
              "05 ?? ?? ?? ?? 48 89 41 08 0F B7 41 64 66 85 C0 0F 84",
              R.Text(), m)) {
        R.Set(RenderTargetDtor, m.at, 1, "pattern");
        R.Set(RenderTargetVtable, m.cap[0], 1, "lea in RenderTargetDtor");
    } else {
        R.Fail(RenderTargetVtable, Status::Blocked, 0, "", "needs RenderTargetDtor");
    }

    // Focus culling.
    if (R.One(SceneGather, "48 89 6C 24 18 57 41 54 41 57 48 81 EC ?? ?? 00 00 8B 81 ?? ?? 00 00 4D 8B F9", R.Text(), m))
        R.Set(SceneGather, m.at, 1, "pattern");
    // The render side calls the processor inline (worker -1) when its status is not 1; the AVX build puts a vzeroupper
    // before the call. The register that holds the context differs between builds (the REX byte). The second way is the
    // processor's own code: status = 1, then its result queue is emptied.
    {
        std::optional<uint64_t> call, body;
        if (auto c = R.Only("?? 8B 88 [d32] 8B 81 [d32] 83 F8 01 74 ?? 45 33 C9 4C 8D 44 24 ??", R.Text())) {
            uint32_t at = c->at + 26;
            if (R.MatchesAt(at, "C5 F8 77")) at += 3;
            int32_t rel = 0;
            if (R.MatchesAt(at, "E8") && R.pe_.Read(at + 1, rel)) call = at + 5 + (int64_t)rel;
        }
        if (auto c = R.Only("C7 87 00 02 00 00 01 00 00 00 4C 8D 5F 58 49 8B 43 08 48 8D 8F A0 00 00 00", R.Text()))
            if (uint32_t f = R.pe_.FuncStart(c->at)) body = f;
        R.Either(SceneProcess, call, "inline call on the render side", body, "function that sets the status");
        if (R.Ok(SceneProcess))
            R.Require(SceneProcess, R.pe_.FuncStart(R.Get(SceneProcess)) == R.Get(SceneProcess), "not a function start");
    }
    R.PatternAt(SceneProcess, "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 20 48 8B F9");
    if (R.One(MainQueueCopy, "48 89 5C 24 08 48 89 74 24 18 57 48 81 EC ?? ?? 00 00 4C 63 82 [d32]", R.Text(), m)) {
        R.Set(MainQueueCopy, m.at, 1, "pattern");
    }
    // The context's view field: CBeginEye stores it, the queue copy reads it.
    {
        std::optional<uint64_t> store, load;
        if (R.Ok(BeginEyeExecute))
            if (auto c = R.Only("48 8B 89 [d32] 8B 83 [d32] 89 81 [d32]", R.In(BeginEyeExecute))) store = c->cap[2];
        if (R.Ok(MainQueueCopy)) load = m.cap[0];
        R.Either(CtxView, store, "operand in CBeginEye Execute", load, "operand of MainQueueCopy");
    }

    // TAA: the target release function (integer code) gives the CTAAControl vtable, resolve and locks are its slots.
    if (R.One(TaaReleaseTargets,
              "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 4C 8D 81 [d32] 48 8B D9 48 8D 51 [d8] E8 [rip]", R.Text(),
              m)) {
        R.Set(TaaReleaseTargets, m.at, 1, "pattern");
        R.Set(TaaFirstTextures, m.cap[0], 1, "operand of TaaReleaseTargets");
        R.Set(TaaFirstTargets, m.cap[1], 1, "operand of TaaReleaseTargets");
        R.Set(TaaReleaseArray, m.cap[2], 1, "call in TaaReleaseTargets");
        R.PatternAt(TaaReleaseArray, "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 20 4D 8B "
                                     "F0 48 8B DA 4C 2B F2 BE 03 00 00 00");
    } else {
        for (Id id : {TaaFirstTextures, TaaFirstTargets, TaaReleaseArray})
            R.Fail(id, Status::Blocked, 0, "", "needs TaaReleaseTargets");
    }
    R.VtableOf(TaaVtable, TaaReleaseTargets, 0x100);
    R.SlotOf(TaaResolve, TaaVtable, 0x40);
    R.SlotOf(TaaLocks, TaaVtable, 0x38);
    R.PatternAt(TaaResolve, "48 8B C4 48 89 58 20 4C 89 40 18 48 89 50 10 55 56 57 41 54 41 55 41 56 41 57");
    R.PatternAt(TaaLocks, "48 8B C4 48 89 58 18 44 89 48 20 48 89 50 10 55 56 57 41 54 41 55 41 56 41 57");
    if (R.Needs(TaaResolveDeviceLoad, {TaaResolve}) &&
        R.One(TaaResolveDeviceLoad, "48 8B 0D [rip] 48 8D 15 ?? ?? ?? ??", R.In(TaaResolve), m, "pattern in TaaResolve")) {
        R.Set(TaaResolveDeviceLoad, m.at, 1, "pattern in TaaResolve");
        R.Set(EngineDevice, m.cap[0], 1, "operand at TaaResolveDeviceLoad");
    } else {
        R.Fail(EngineDevice, Status::Blocked, 0, "", "needs TaaResolveDeviceLoad");
    }
    if (R.Ok(CreateRenderTarget) && R.Ok(EngineDevice)) {
        std::vector<Match> d = R.pe_.Find(Pattern("74 05 48 8B C3 EB ?? 48 8B 0D [rip] 48 8B 01"),
                                          {{(uint32_t)R.Get(CreateRenderTarget), (uint32_t)R.Get(CreateRenderTarget) + 0x40}});
        R.Agree(EngineDevice, d.size() == 1, d.empty() ? 0 : d[0].cap[0], "load in CreateRenderTarget");
    }
    if (R.One(TaaCreateTarget, "4C 8B DC 49 89 7B 20 89 54 24 10 55 41 54 41 55 41 56 41 57 49 8D 6B 98", R.Text(), m))
        R.Set(TaaCreateTarget, m.at, 1, "pattern");

    // Forward pass recording: the velocity sub-passes read their pass keys inside ForwardDraw.
    R.ClassVtable(VtFwdBuild, "CForwardBuildCommandThread");
    if (R.One(VelPassKeyA, "FF FF FF FF 4C 89 44 24 20 41 FF 92 ?? ?? 00 00 48 8B 15 [rip] 44 8B CE", R.Text(), m,
              "first velocity sub-pass key load")) {
        R.Set(VelPassKeyA, m.cap[0], 1, "first velocity sub-pass key load");
        if (uint32_t f = R.pe_.FuncStart(m.at)) R.Set(ForwardDraw, f, 1, "function of the velocity key loads");
        else R.Fail(ForwardDraw, Status::Missing, 0, "function of the velocity key loads", "no unwind entry");
    } else {
        R.Fail(ForwardDraw, Status::Blocked, 0, "", "needs VelPassKeyA");
    }
    if (R.One(VelPassKeyB, "C7 85 ?? ?? 00 00 FF FF FF FF 41 FF 92 ?? ?? 00 00 48 8B 15 [rip] 44 8B CE", R.Text(), m,
              "second velocity sub-pass key load")) {
        R.Set(VelPassKeyB, m.cap[0], 1, "second velocity sub-pass key load");
        if (R.Ok(ForwardDraw)) R.Require(VelPassKeyB, R.pe_.FuncStart(m.at) == R.Get(ForwardDraw), "not in ForwardDraw");
    }
    if (R.Ok(ForwardDraw) && R.Ok(VtFwdBuild)) {
        // CForwardBuildCommandThread Execute -> a function that queues jobs -> the job calls ForwardDraw.
        bool linked = false;
        if (uint32_t exec = R.pe_.Slot(R.Get(VtFwdBuild), 0x48))
            for (uint32_t c : R.pe_.Calls(exec, true))
                for (uint32_t job : R.pe_.LeaTargets(c))
                    if (R.Calls(job, R.Get(ForwardDraw))) linked = true;
        R.Require(ForwardDraw, linked, "no CForwardBuildCommandThread job calls it");
    }
    R.PatternAt(ForwardDraw, "48 8B C4 4C 89 48 20 44 89 40 18 55 53 41 55 48 8D A8");

    // Live track: build and render task classes; the build Execute gives the recording, the manager and two fields.
    R.ClassVtable(VtLtBuild, "CLiveTrackBuildCommandThread");
    R.SlotOf(LtBuildExecute, VtLtBuild, 0x48);
    R.ClassVtable(VtLtRender, "CLiveTrackRender");
    R.SlotOf(LtRenderExecute, VtLtRender, 0x48);
    if (R.Needs(LtBuildRecord, {LtBuildExecute}) &&
        R.One(LtBuildRecord,
              "48 8B 81 [d32] 48 8B D9 80 78 01 00 74 ?? 80 38 00 74 ?? 48 83 B8 [d32] 00 74 ?? E8 [rip] 48 83 B8 [d32] 00 74 ?? "
              "48 8B CB E8 ?? ?? ?? ?? 48 8B CB 48 83 C4 20 5B E9 [rip]",
              R.In(LtBuildExecute), m, "pattern in LtBuildExecute")) {
        const char* how = "operand in LtBuildExecute";
        R.Set(LtBuildRecord, m.cap[4], 1, "tail call in LtBuildExecute");
        R.Set(CtxLtBuffers, m.cap[1], 1, how);
        R.Set(LtManagerGetter, m.cap[2], 1, "call in LtBuildExecute");
        R.Set(LtManagerTrack, m.cap[3], 1, how);
        if (R.Ok(TaskCtx)) R.Require(LtBuildRecord, m.cap[0] == R.Get(TaskCtx), "other task context field");
    } else {
        for (Id id : {CtxLtBuffers, LtManagerGetter, LtManagerTrack}) R.Fail(id, Status::Blocked, 0, "", "needs LtBuildRecord");
    }
    if (R.Needs(LtManager, {LtManagerGetter}) &&
        R.One(LtManager, "48 8D 05 [rip] 48 83 C4 28 C3", R.In(LtManagerGetter), m, "lea in the manager getter"))
        R.Set(LtManager, m.cap[0], 1, "lea in the manager getter");

    // Live track section meshes: the index list function (integer code) has one caller, the section's ctor, which makes
    // two vertex buffers (positions, attributes).
    if (R.One(LtSectionIndices,
              "4C 89 4C 24 20 89 4C 24 08 55 41 54 41 55 41 56 48 83 EC ?? 44 8B 5C 24 ?? 4D 8B F0 44 8B C1 41 B9 01 00 "
              "00 00 FF C9",
              R.Text(), m))
        R.Set(LtSectionIndices, m.at, 1, "pattern");
    R.SlotOf(CreateVertexBuffer, DeviceVtable, 0x7c8);
    if (R.Needs(LtSectionCtor, {LtSectionIndices})) {
        const std::vector<uint32_t> c = R.pe_.Callers((uint32_t)R.Get(LtSectionIndices));
        if (c.size() == 1) {
            R.Set(LtSectionCtor, c[0], 1, "caller of LtSectionIndices");
            R.Require(LtSectionCtor, R.pe_.Find(Pattern("FF ?? C8 07 00 00"), R.In(LtSectionCtor)).size() == 2,
                      "not two CreateVertexBuffer calls");
            R.Require(LtSectionCtor, R.pe_.Find(Pattern("89 41 18 48 89 41 28"), R.In(LtSectionCtor)).size() == 1,
                      "other fields for the vertex count and the cells");
        } else {
            R.Fail(LtSectionCtor, c.empty() ? Status::Missing : Status::Ambiguous, (uint32_t)c.size(),
                   "caller of LtSectionIndices", Fmt("%zu callers", c.size()));
        }
    }

    // MVR phases.
    R.ClassVtable(VtPhase1, "CPhase1Render");
    R.SlotOf(Phase1Execute, VtPhase1, 0x48);
    R.ClassVtable(VtBuild, "CPhase1BuildCommandThread");
    R.SlotOf(BuildExecute, VtBuild, 0x48);
    R.ClassVtable(VtSsao, "CSSAORender");
    R.SlotOf(SsaoExecute, VtSsao, 0x48);
    R.ClassVtable(VtPhase2, "CPhase2Render");
    R.SlotOf(Phase2Execute, VtPhase2, 0x48);
    R.ClassVtable(VtPhase3, "CPhase3Render");
    R.SlotOf(Phase3Execute, VtPhase3, 0x48);

    // The context's per view camera slots (3 pointers each): the view camera functor fills those of view 0, CSSAORender
    // reads the first one of the current view. The mod writes them and the camera blocks at +0x190, so that is checked too.
    {
        std::optional<uint64_t> fill, read;
        const auto f = R.Only("48 89 B2 [d32] 48 8B CE 48 89 B2 [d32] 48 89 B2 [d32] 48 81 C2 [d32]", R.Text());
        if (f && f->cap[1] == f->cap[0] + 8 && f->cap[2] == f->cap[0] + 16) fill = f->cap[0];
        if (R.Ok(SsaoExecute)) {
            const auto c = R.Only("49 63 80 [d32] 48 8D 14 40 49 8B 06 4D 8B A4 D0 [d32]", R.In(SsaoExecute));
            if (c && R.Ok(CtxView) && c->cap[0] == R.Get(CtxView)) read = c->cap[1];
        }
        R.Either(CtxSlots, fill, "stores in the view camera functor", read, "operand in CSSAORender Execute");
        if (f) R.Require(CtxSlots, f->cap[3] == 0x190, "other place of the camera blocks");
    }

    // Every task class shares the leaf 'is group' and Finish.
    for (Id vt : {VtBonnet, VtHdr, VtEndFrame, VtFwdBuild, VtLtBuild, VtLtRender, VtPhase1, VtBuild, VtSsao, VtPhase2,
                  VtPhase3}) {
        if (!R.Ok(vt)) continue;
        if (R.Ok(LeafIsGroup)) R.Require(vt, R.pe_.Slot(R.Get(vt), 0x28) == R.Get(LeafIsGroup), "other +0x28");
        if (R.Ok(TaskFinish)) R.Require(vt, R.pe_.Slot(R.Get(vt), 0x38) == R.Get(TaskFinish), "other +0x38");
    }
}

}  // namespace

Result Run(const Image& image, const std::vector<Id>& fail) {
    Result r;
    auto t0 = std::chrono::steady_clock::now();
    Pe pe;
    r.imageError = pe.Open(image);
    if (r.imageError.empty()) {
        Runner run(pe, r, fail);
        Spec(run);
    }
    r.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return r;
}

bool Needs(Module m, Id id) {
    const Module of = ModuleOf(id);
    if (of == Module::Check) return false;
    if (of == m) return true;
    // MVR waits for the engine's workers through the device global; its passes run in the executor patch.
    const bool mvr = of == Module::Core || of == Module::Watchdog || of == Module::Mvr || id == Id::EngineDevice;
    switch (m) {
    case Module::Watchdog:
    case Module::Clones:
    case Module::Cull: return of == Module::Core;
    case Module::Mvr:
    case Module::Fwd:
    case Module::LiveTrack: return mvr;
    case Module::Probe: return of == Module::Core || id == Id::CtxView;
    default: return false;
    }
}

bool Find(const std::string& name, Id* out) {
    for (size_t i = 0; i < kCount; ++i)
        if (_stricmp(name.c_str(), kDefs[i].name) == 0) {
            *out = (Id)i;
            return true;
        }
    return false;
}

const char* Name(Id id) { return (size_t)id < kCount ? kDefs[(int)id].name : "?"; }
const char* Describe(Id id) { return (size_t)id < kCount ? kDefs[(int)id].desc : "?"; }
Kind KindOf(Id id) { return kDefs[(int)id].kind; }
Module ModuleOf(Id id) { return kDefs[(int)id].module; }

const char* Name(Status s) {
    switch (s) {
    case Status::Ok: return "ok";
    case Status::Missing: return "MISSING";
    case Status::Ambiguous: return "AMBIGUOUS";
    case Status::Mismatch: return "MISMATCH";
    case Status::Blocked: return "blocked";
    case Status::Runtime: return "runtime";
    }
    return "?";
}

const char* Name(Module m) {
    switch (m) {
    case Module::Core: return "core";
    case Module::Watchdog: return "watchdog";
    case Module::Clones: return "clones";
    case Module::Cull: return "cull";
    case Module::Taa: return "taa";
    case Module::Mvr: return "mvr";
    case Module::Fwd: return "fwd";
    case Module::LiveTrack: return "livetrack";
    case Module::LiveTrackMesh: return "ltmesh";
    case Module::Probe: return "probe";
    case Module::Check: return "check";
    }
    return "?";
}

namespace {
#define QVFR_KNOWN(id, value) {Id::id, value},
const KnownValue kAms2Avx_e7eee338[] = {
#include "resolve_known_ams2avx_e7eee338.inc"
};
const KnownValue kAms2Avx_288ccfba[] = {
#include "resolve_known_ams2avx_288ccfba.inc"
};
const KnownValue kAms2Avx_aa43bd68[] = {
#include "resolve_known_ams2avx_aa43bd68.inc"
};
#undef QVFR_KNOWN
const KnownBuild kKnown[] = {
    {"AMS2AVX.exe", "e7eee338fc3463aabc92806daf13fa3343c74a12c3732a277ab7a3822c435555", 43061832, kAms2Avx_e7eee338,
     std::size(kAms2Avx_e7eee338)},
    {"AMS2AVX.exe", "288ccfba8284d83205cae12ac3195cf2631835b0b08b14b0324ef0b5fc487169", 43051592, kAms2Avx_288ccfba,
     std::size(kAms2Avx_288ccfba)},
    // The same 1.7.0.24 with other bytes outside the scanned code: the same values.
    {"AMS2AVX.exe", "42e6d5263f8d0e039ae0d5a82d8b5d343bcfd2596ae7c215a373125842fb0ace", 43051592, kAms2Avx_288ccfba,
     std::size(kAms2Avx_288ccfba)},
    {"AMS2AVX.exe", "aa43bd68c245a8db0874ff28278bd4dc1ba9de9deb446fb3c1ebd8e3380d8b07", 42980424, kAms2Avx_aa43bd68,
     std::size(kAms2Avx_aa43bd68)},
};
}  // namespace

const KnownBuild* FindKnownBuild(const std::string& sha256) {
    for (const KnownBuild& b : kKnown)
        if (sha256 == b.sha256) return &b;
    return nullptr;
}

const KnownBuild* KnownBuilds(size_t* count) {
    if (count) *count = std::size(kKnown);
    return kKnown;
}

const KnownBuild* MatchKnownBuild(const std::string& file, const Result& r) {
    for (const KnownBuild& b : kKnown) {
        if (!file.empty() && _stricmp(file.c_str(), b.file) != 0) continue;
        bool listed[kCount] = {};
        bool same = true;
        for (size_t k = 0; k < b.count && same; ++k) {
            const Item& it = r.items[(int)b.values[k].id];
            const uint64_t v = b.values[k].value;
            listed[(int)b.values[k].id] = true;
            same = (it.status == Status::Ok && it.value == v) ||
                   (it.status == Status::Runtime &&
                    std::find(it.candidates.begin(), it.candidates.end(), v) != it.candidates.end());
        }
        if (same && std::all_of(std::begin(listed), std::end(listed), [](bool l) { return l; })) return &b;
    }
    return nullptr;
}

}  // namespace qvfr::resolve
