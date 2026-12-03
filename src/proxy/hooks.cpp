#include "hooks.h"

#include <windows.h>

#include <MinHook.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "common.h"
#include "diag.h"
#include "sysinfo.h"

namespace qvfr::hooks {

namespace {

using resolve::Kind;
using resolve::Status;

std::once_flag g_once;
bool g_mhOk = false;
bool g_engine = false;
uintptr_t g_base = 0;
std::mutex g_m;
std::vector<void*> g_targets;

// The values in use: from the known build's table, or (an item the scan left with several candidates) picked in the game.
bool g_has[resolve::kCount] = {};
uint64_t g_value[resolve::kCount] = {};
std::vector<uint64_t> g_candidates[resolve::kCount];
std::atomic<uint64_t> g_picked[resolve::kCount];

bool IsAddress(Id id) {
    Kind k = resolve::KindOf(id);
    return k == Kind::Func || k == Kind::Code || k == Kind::Vtable || k == Kind::Global;
}

void ScanInto(const resolve::Image* image, resolve::Result* out) { *out = resolve::Run(*image); }

// The image of a loaded exe is mapped whole, but a part another program unmapped must not take the game down.
bool ScanGuarded(const resolve::Image* image, resolve::Result* out) {
    __try {
        ScanInto(image, out);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                  : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

// Scans the loaded exe and compares every value with the known build's table. Returns the number of differences
// (-1 when the scan could not run).
int CheckScan(const std::string& file) {
    auto dos = (const IMAGE_DOS_HEADER*)g_base;
    auto nt = (const IMAGE_NT_HEADERS64*)(g_base + dos->e_lfanew);
    const resolve::Image image{(const uint8_t*)g_base, nt->OptionalHeader.SizeOfImage, g_base};
    auto r = std::make_unique<resolve::Result>();
    if (!ScanGuarded(&image, r.get())) {
        Log("ERROR: Resolve: access violation while scanning %s in memory; the build's table is used", file.c_str());
        return -1;
    }
    if (!r->imageError.empty()) {
        Log("ERROR: Resolve: %s in memory is not usable for the scan (%s); the build's table is used", file.c_str(),
            r->imageError.c_str());
        return -1;
    }
    int equal = 0, differ = 0;
    for (size_t i = 0; i < resolve::kCount; ++i) {
        const Id id = (Id)i;
        const resolve::Item& it = r->items[i];
        const bool same =
            (it.status == Status::Ok && it.value == g_value[i]) ||
            (it.status == Status::Runtime &&
             std::find(it.candidates.begin(), it.candidates.end(), g_value[i]) != it.candidates.end());
        if (same) {
            ++equal;
            continue;
        }
        ++differ;
        Log("ERROR: Resolve: %s: the scan gives %s 0x%llX (%s%s%s), the table 0x%llX; the table value is used",
            resolve::Name(id), resolve::Name(it.status), (unsigned long long)it.value, it.how.c_str(),
            it.note.empty() ? "" : "; ", it.note.c_str(), (unsigned long long)g_value[i]);
    }
    Log("Resolve: scan of %s in memory: %zu values in %.0f ms, %d equal to the table, %d differ", file.c_str(),
        resolve::kCount, r->ms, equal, differ);
    return differ;
}

void IdentifyExe() {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    fs::path path = exe;
    std::string file = Narrow(path.filename().wstring());
    std::error_code ec;
    uint64_t size = fs::file_size(path, ec);
    size_t knownCount = 0;
    const resolve::KnownBuild* builds = resolve::KnownBuilds(&knownCount);
    const resolve::KnownBuild* byName = nullptr;
    for (size_t i = 0; i < knownCount; ++i)
        if (_stricmp(file.c_str(), builds[i].file) == 0) byName = &builds[i];
    const char* supported = knownCount ? builds[0].file : "?";
    if (!byName) {
        Log("Hooks: %s (%llu B) is not the supported %s; engine hooks off", file.c_str(), (unsigned long long)size,
            supported);
        diag::Set("Game", file + " (not " + supported + "): quad views off");
        diag::Report(diag::Level::Serious, "exe",
                     "The game runs as %s. The mod's quad views work only with %s, so the game renders as without "
                     "the mod.",
                     file.c_str(), supported);
        return;
    }
    if (ec || size != byName->size) {
        Log("Hooks: %s (%llu B) is not the supported %s (%llu B); engine hooks off", file.c_str(),
            (unsigned long long)size, byName->file, (unsigned long long)byName->size);
        diag::Set("Game", file + " of an unsupported build (" + std::to_string(size) + " B): quad views off");
        diag::Report(diag::Level::Serious, "exe-build",
                     "This %s build (%llu B) is not the one this mod version supports, probably after a game update. "
                     "Quad views are off and the game renders as without the mod; look for a mod update.",
                     file.c_str(), (unsigned long long)size);
        return;
    }
    double t0 = NowMs();
    std::string sha = sysinfo::HashFile(path, BCRYPT_SHA256_ALGORITHM);
    const resolve::KnownBuild* known = resolve::FindKnownBuild(sha);
    if (!known) {
        Log("Hooks: %s SHA256 %s differs from the supported build %s (game update?); engine hooks off", file.c_str(),
            sha.c_str(), byName->sha256);
        diag::Set("Game", file + " of an unsupported build (SHA256 " + sha.substr(0, 8) + "...): quad views off");
        diag::Report(diag::Level::Serious, "exe-build",
                     "This %s build (SHA256 %.8s...) is not the one this mod version supports (%.8s...), probably after "
                     "a game update. Quad views are off and the game renders as without the mod; look for a mod update.",
                     file.c_str(), sha.c_str(), byName->sha256);
        return;
    }
    const double shaMs = NowMs() - t0;
    for (size_t k = 0; k < known->count; ++k) {
        g_has[(int)known->values[k].id] = true;
        g_value[(int)known->values[k].id] = known->values[k].value;
    }
    int missing = 0;
    for (size_t i = 0; i < resolve::kCount; ++i)
        if (!g_has[i]) {
            Log("ERROR: Resolve: %s has no value in the table of this build", resolve::Name((Id)i));
            ++missing;
        }
    if (missing) {
        Log("Hooks: the table of this build lacks %d values; engine hooks off", missing);
        diag::Set("Game", file + ", supported build, incomplete table: quad views off");
        return;
    }
    const int differ = CheckScan(file);
    if (differ) {
        diag::Report(diag::Level::Warning, "exe-scan",
                     "%s is the supported build, but the mod's scan of the game in memory does not agree with the "
                     "build's table (%s). The mod uses the table; please send qvfr.log to the mod's author.",
                     file.c_str(), differ < 0 ? "the scan did not run" : "values differ");
    }
    g_engine = true;
    diag::Set("Game", file + ", supported build (SHA256 " + sha.substr(0, 8) + "...)");
    Log("Hooks: %s build matches (SHA256 checked in %.0f ms), %zu values from the build's table, engine hooks available",
        file.c_str(), shaMs, resolve::kCount);
}

}  // namespace

bool Readable(const void* p, size_t n) {
    if (!p || n == 0) return false;
    uintptr_t a = (uintptr_t)p, end = a + n;
    if (end < a) return false;
    while (a < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((const void*)a, &mbi, sizeof(mbi))) return false;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || mbi.Protect == 0) return false;
        const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                               PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        if (!(mbi.Protect & readable)) return false;
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    return true;
}

bool TryRead(const void* p, void* out, size_t n) {
    if (!p || !out || n == 0) return false;
    __try {
        memcpy(out, p, n);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == STATUS_GUARD_PAGE_VIOLATION
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

bool Init() {
    std::call_once(g_once, [] {
        g_base = (uintptr_t)GetModuleHandleW(nullptr);
        MH_STATUS st = MH_Initialize();
        if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
            Log("Hooks: MinHook initialization failed (%s); no hooks", MH_StatusToString(st));
            return;
        }
        g_mhOk = true;
        IdentifyExe();
    });
    return g_mhOk;
}

bool EngineAvailable() { return g_engine; }
uintptr_t ExeBase() { return g_base; }

uintptr_t Address(Id id) {
    if (!g_engine || (size_t)id >= resolve::kCount || !IsAddress(id)) return 0;
    if (g_has[(int)id]) return g_base + (uintptr_t)g_value[(int)id];
    const uint64_t picked = g_picked[(int)id].load();
    return picked ? g_base + (uintptr_t)picked : 0;
}

size_t Value(Id id) {
    if (!g_engine || (size_t)id >= resolve::kCount || IsAddress(id) || !g_has[(int)id]) return 0;
    return (size_t)g_value[(int)id];
}

bool Matches(Id id, uintptr_t address) {
    if (!g_engine || (size_t)id >= resolve::kCount || !IsAddress(id) || address < g_base) return false;
    const uint64_t rva = address - g_base;
    if (g_has[(int)id]) return rva == g_value[(int)id];
    const std::vector<uint64_t>& c = g_candidates[(int)id];
    if (std::find(c.begin(), c.end(), rva) == c.end()) return false;
    uint64_t expected = 0;
    if (g_picked[(int)id].compare_exchange_strong(expected, rva)) {
        Log("Resolve: %s picked in the game: RVA 0x%llX (one of %zu candidates)", resolve::Name(id),
            (unsigned long long)rva, c.size());
        return true;
    }
    return expected == rva;
}

const char* Name(Id id) { return (size_t)id < resolve::kCount ? resolve::Name(id) : "?"; }

bool CreateAt(void* target, void* detour, void** original, const char* name) {
    if (!g_mhOk || !target) return false;
    std::lock_guard lock(g_m);
    MH_STATUS st = MH_CreateHook(target, detour, original);
    if (st == MH_OK) st = MH_EnableHook(target);
    if (st != MH_OK) {
        Log("Hooks: cannot hook %s at %p (%s)", name, target, MH_StatusToString(st));
        return false;
    }
    g_targets.push_back(target);
    return true;
}

bool Create(Id id, void* detour, void** original) {
    uintptr_t addr = Address(id);
    if (!addr) return false;
    return CreateAt((void*)addr, detour, original, resolve::Name(id));
}

void DisableAll() {
    if (!g_mhOk) return;
    std::lock_guard lock(g_m);
    if (g_targets.empty()) return;
    MH_STATUS st = MH_DisableHook(MH_ALL_HOOKS);
    Log("Hooks: %zu hooks disabled (%s)", g_targets.size(), MH_StatusToString(st));
}

void EnableAll() {
    if (!g_mhOk) return;
    std::lock_guard lock(g_m);
    if (g_targets.empty()) return;
    MH_STATUS st = MH_EnableHook(MH_ALL_HOOKS);
    Log("Hooks: %zu hooks enabled again (%s)", g_targets.size(), MH_StatusToString(st));
}

}  // namespace qvfr::hooks
