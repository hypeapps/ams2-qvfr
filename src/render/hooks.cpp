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
#include "context_hooks.h"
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

bool g_unverified = false;
std::string g_sha;  // of the exe, lower case hex
std::string g_offWhy = "the engine values are not available";
bool g_ready[resolve::kModules] = {};
std::string g_lacks[resolve::kModules];
std::vector<std::string> g_checks;  // checks in the game that fail on purpose ([debug] resolve_fail)
fs::path g_state;                   // what earlier starts found on unverified builds, by SHA256
std::atomic<bool> g_checkFailed{false};

struct TestScenario {
    const char* name;
    const char* fail;  // as [debug] resolve_fail
};
// [debug] resolve_test=1 runs one per start of the game, in this order. The first clears what the cycle before
// remembered of the build; the last needs the failure the one before it remembers.
const TestScenario kTestScenarios[] = {
    {"unverified build: every value from the scan, all modules on", ""},
    {"SceneProcess fails: only focus culling off", "SceneProcess"},
    {"CmdBufVtable fails: only MVR off, quad views and DLAA on", "CmdBufVtable"},
    {"TaaResolveDeviceLoad fails: with the game's TAA on, quad views off, stereo at the SteamVR size",
     "TaaResolveDeviceLoad"},
    {"BuilderLoopCmp fails: quad views off, the game renders stereo at the SteamVR size", "BuilderLoopCmp"},
    {"the camera check fails in the game: outer only after a few seconds, remembered for the next start",
     "camera_check"},
    {"the failure the last start remembered: engine hooks off on this build", ""},
};

bool IsAddress(Id id) {
    Kind k = resolve::KindOf(id);
    return k == Kind::Func || k == Kind::Code || k == Kind::Vtable || k == Kind::Global;
}

void ScanInto(const resolve::Image* image, const std::vector<Id>* fail, resolve::Result* out) {
    *out = resolve::Run(*image, *fail);
}

// The image of a loaded exe is mapped whole, but a part another program unmapped must not take the game down.
bool ScanGuarded(const resolve::Image* image, const std::vector<Id>* fail, resolve::Result* out) {
    __try {
        ScanInto(image, fail, out);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                  : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

// Scans the loaded exe; false (with an ERROR line) when the scan could not run.
bool Scan(const std::string& file, const std::vector<Id>& fail, resolve::Result* r) {
    auto dos = (const IMAGE_DOS_HEADER*)g_base;
    auto nt = (const IMAGE_NT_HEADERS64*)(g_base + dos->e_lfanew);
    const resolve::Image image{(const uint8_t*)g_base, nt->OptionalHeader.SizeOfImage, g_base};
    if (!ScanGuarded(&image, &fail, r)) {
        Log("ERROR: Resolve: access violation while scanning %s in memory", file.c_str());
        return false;
    }
    if (!r->imageError.empty()) {
        Log("ERROR: Resolve: %s in memory is not usable for the scan (%s)", file.c_str(), r->imageError.c_str());
        return false;
    }
    return true;
}

// Compares every value of the scan with the known build's table. Returns the number of differences (-1 when the scan
// could not run).
int CheckScan(const std::string& file) {
    auto r = std::make_unique<resolve::Result>();
    if (!Scan(file, {}, r.get())) {
        Log("Resolve: the build's table is used without the scan check");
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

void ComputeModules() {
    for (int m = 0; m < resolve::kModules; ++m) {
        if ((Module)m == Module::Check) continue;
        std::string lacks;
        int n = 0;
        for (size_t i = 0; i < resolve::kCount; ++i) {
            if (!resolve::Needs((Module)m, (Id)i) || g_has[i] || !g_candidates[i].empty()) continue;
            if (n++ < 4) lacks += std::string(lacks.empty() ? "" : ", ") + resolve::Name((Id)i);
        }
        if (n > 4) lacks += " and " + std::to_string(n - 4) + " more";
        g_ready[m] = n == 0;
        g_lacks[m] = n ? "the scan did not find " + lacks : "";
    }
    // With the game's TAA on, the focus views need their own TAA history (taa_views): with outer R's, focus L gets the
    // right eye's history and the two eyes no longer match.
    const int core = (int)Module::Core, taa = (int)Module::Taa;
    if (g_ready[core] && !g_ready[taa] && Cfg().taaViews && sysinfo::GameSetting("temporalantialiasenabled") == "1") {
        const std::string why = "the game's TAA is on and the focus views' own TAA is not available: " + g_lacks[taa];
        for (int m = 0; m < resolve::kModules; ++m) {
            if ((Module)m == Module::Check || (Module)m == Module::Taa || !g_ready[m]) continue;
            bool needsCore = (Module)m == Module::Core;
            for (size_t i = 0; i < resolve::kCount && !needsCore; ++i)
                needsCore = resolve::ModuleOf((Id)i) == Module::Core && resolve::Needs((Module)m, (Id)i);
            if (!needsCore) continue;
            g_ready[m] = false;
            g_lacks[m] = why;
        }
    }
}

// "core on, cull OFF (the scan did not find SceneProcess), ..."; off: only the modules that are off.
std::string ModulesText(bool offOnly) {
    std::string s;
    for (int m = 0; m < resolve::kModules; ++m) {
        if ((Module)m == Module::Check || (offOnly && g_ready[m])) continue;
        s += s.empty() ? "" : ", ";
        s += resolve::Name((Module)m);
        s += g_ready[m] ? " on" : offOnly ? "" : " OFF (" + g_lacks[m] + ")";
    }
    return s;
}

std::string StateGet(const wchar_t* key) {
    wchar_t buf[512] = {};
    GetPrivateProfileStringW(Widen(g_sha).c_str(), key, L"", buf, 512, g_state.c_str());
    return Narrow(buf);
}

void StateSet(const wchar_t* key, const std::string& value) {
    WritePrivateProfileStringW(Widen(g_sha).c_str(), key, value.empty() ? nullptr : Widen(value).c_str(),
                               g_state.c_str());
}

void StateClear() { WritePrivateProfileStringW(Widen(g_sha).c_str(), nullptr, nullptr, g_state.c_str()); }

// The scenario of this start; the next start gets the next one (x64\qvfr\resolve_test.txt holds its number).
int NextTestScenario() {
    const fs::path f = ModuleDir() / L"qvfr" / L"resolve_test.txt";
    int i = 0;
    if (FILE* in = _wfopen(f.c_str(), L"r")) {
        if (fscanf(in, "%d", &i) != 1) i = 0;
        fclose(in);
    }
    const int n = (int)std::size(kTestScenarios);
    if (i < 0 || i >= n) i = 0;
    if (FILE* out = _wfopen(f.c_str(), L"w")) {
        fprintf(out, "%d\n", (i + 1) % n);
        fclose(out);
    }
    return i;
}

void ParseFail(const std::string& list, std::vector<Id>& items) {
    for (size_t b = 0; b < list.size();) {
        size_t e = list.find_first_of(", ", b);
        if (e == std::string::npos) e = list.size();
        const std::string name = list.substr(b, e - b);
        b = e + 1;
        if (name.empty()) continue;
        Id id;
        if (resolve::Find(name, &id))
            items.push_back(id);
        else if (name == "camera_check")
            g_checks.push_back(name);
        else
            Log("Settings: [debug] resolve_fail: %s is neither an item of the scan nor camera_check; ignored",
                name.c_str());
    }
}

void TableValues(const std::string& file, const resolve::KnownBuild* known, double shaMs) {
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
        g_offWhy = "the mod's table of this build is incomplete";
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
    ComputeModules();
    diag::Set("Game", file + ", supported build (SHA256 " + g_sha.substr(0, 8) + "...)");
    Log("Hooks: %s build matches (SHA256 checked in %.0f ms), %zu values from the build's table, engine hooks available",
        file.c_str(), shaMs, resolve::kCount);
}

// The scan found every value of a known build the same under another SHA256: that build's table, as for the build.
void MatchedValues(const std::string& file, const resolve::KnownBuild* same) {
    g_unverified = false;
    for (auto& c : g_candidates) c.clear();
    for (size_t k = 0; k < same->count; ++k) {
        g_has[(int)same->values[k].id] = true;
        g_value[(int)same->values[k].id] = same->values[k].value;
    }
    g_engine = true;
    ComputeModules();
    const std::string base = std::string(same->sha256).substr(0, 8);
    diag::Set("Game", file + ", supported build's code (SHA256 " + g_sha.substr(0, 8) + "..., the values of " + base +
                          "...)");
    Log("Hooks: %s is not in the mod's table by its SHA256, but the scan finds every value of the supported build %s... "
        "the same; %zu values from that build's table, engine hooks available",
        file.c_str(), base.c_str(), same->count);
}

// match: a build not in the table takes a known build's table when the scan finds all of its values the same.
void ScanValues(const std::string& file, const resolve::KnownBuild* known, const std::vector<Id>& fail,
                bool clearState, bool match) {
    g_unverified = true;
    const std::string build = file + ", unverified build (SHA256 " + g_sha.substr(0, 8) + "...)";
    const char* why = known ? "(a test of the mod's scan: [debug] resolve_table=0, resolve_fail or resolve_test)"
                            : "(probably after a game update)";
    Log("Resolve: %s; the values come from the scan of the game in memory",
        known ? "the mod's table of this build is not used ([debug] resolve_table=0, resolve_fail or resolve_test)"
              : "not in the mod's table by its SHA256");
    auto r = std::make_unique<resolve::Result>();
    if (!Scan(file, fail, r.get())) {
        g_offWhy = "the scan of the game did not run";
        Log("Hooks: %s; engine hooks off", g_offWhy.c_str());
        diag::Set("Game", build + ": quad views off, the scan did not run");
        diag::Report(diag::Level::Serious, "exe-build",
                     "This %s build is not one the mod was checked on %s, and the mod could not scan it. Quad "
                     "views are off and the game renders as without the mod; look for a mod update.",
                     file.c_str(), why);
        return;
    }
    int byStatus[6] = {};
    for (size_t i = 0; i < resolve::kCount; ++i) {
        const Id id = (Id)i;
        const resolve::Item& it = r->items[i];
        ++byStatus[(int)it.status];
        if (it.status == Status::Ok) {
            g_has[i] = true;
            g_value[i] = it.value;
        } else if (it.status == Status::Runtime) {
            g_candidates[i] = it.candidates;
        }
        Log("Resolve: %-24s %-9s %-9s %u hits, %s 0x%llX%s%s%s%s", resolve::Name(id),
            resolve::Name(resolve::ModuleOf(id)), resolve::Name(it.status), it.hits, IsAddress(id) ? "RVA" : "value",
            (unsigned long long)it.value, it.how.empty() ? "" : ", ", it.how.c_str(), it.note.empty() ? "" : "; ",
            it.note.c_str());
    }
    Log("Resolve: scan of %s in memory: %zu values in %.0f ms: %d ok, %d picked in the game, %d missing, %d ambiguous, "
        "%d mismatch, %d blocked",
        file.c_str(), resolve::kCount, r->ms, byStatus[(int)Status::Ok], byStatus[(int)Status::Runtime],
        byStatus[(int)Status::Missing], byStatus[(int)Status::Ambiguous], byStatus[(int)Status::Mismatch],
        byStatus[(int)Status::Blocked]);
    if (match) {
        if (const resolve::KnownBuild* same = resolve::MatchKnownBuild(file, *r)) {
            MatchedValues(file, same);
            return;
        }
        Log("Resolve: the scan does not find the values of any build in the mod's table: an unverified build");
    }

    if (clearState) {
        StateClear();
        Log("Resolve: what earlier starts remembered of this build is cleared (first scenario of the scan test)");
    }
    const std::string revision = std::to_string(resolve::kSpecRevision);
    const std::string stored = StateGet(L"revision");
    if (!stored.empty() && stored != revision) {
        StateClear();
        Log("Resolve: what earlier starts remembered of this build (scan revision %s) is dropped: this mod scans with "
            "revision %s",
            stored.c_str(), revision.c_str());
    } else {
        const std::string failed = StateGet(L"failed");
        if (!failed.empty()) {
            g_offWhy = "a check in the game failed on this build in an earlier start (" + failed + ")";
            Log("ERROR: Resolve: %s; engine hooks off on this build. To try again, delete x64\\qvfr\\%s",
                g_offWhy.c_str(), Narrow(g_state.filename().wstring()).c_str());
            diag::Set("Game", build + ": quad views off after an earlier start");
            diag::Report(diag::Level::Serious, "exe-remembered",
                         "This %s build is not one the mod was checked on, and %s. Quad views are off on this build "
                         "and the game renders as without the mod; look for a mod update.",
                         file.c_str(), g_offWhy.c_str());
            return;
        }
    }
    g_engine = true;
    ComputeModules();
    Log("Resolve: modules: %s", ModulesText(false).c_str());
    const std::string off = ModulesText(true);
    if (!g_ready[(int)Module::Core]) {
        Log("Hooks: quad views off (%s); the game renders stereo as usual", g_lacks[(int)Module::Core].c_str());
        diag::Set("Game", build + ": quad views off");
        diag::Report(diag::Level::Serious, "exe-build",
                     "This %s build is not one the mod was checked on %s, and quad views cannot run on it (%s). Quad "
                     "views are off and the game renders as without the mod; look for a mod update.",
                     file.c_str(), why, g_lacks[(int)Module::Core].c_str());
        return;
    }
    StateSet(L"revision", revision);
    diag::Set("Game", build + ": the mod runs on its scan" + (off.empty() ? "" : "; off: " + off));
    // Every value found and every module on: a note, not a warning.
    const bool complete = byStatus[(int)Status::Missing] + byStatus[(int)Status::Ambiguous] +
                              byStatus[(int)Status::Mismatch] + byStatus[(int)Status::Blocked] ==
                          0;
    if (complete && off.empty()) {
        diag::Report(diag::Level::Info, "exe-unverified",
                     "This %s build is not one the mod was checked on %s. The mod's scan found every value it needs "
                     "and every module runs. If the image looks wrong, set quad views to off and send the newest "
                     "x64\\qvfr\\logs\\qvfr_*.log to the mod's author.",
                     file.c_str(), why);
        return;
    }
    diag::Report(diag::Level::Warning, "exe-unverified",
                 "This %s build is not one the mod was checked on %s. The mod found what it needs in the game and "
                 "runs on its own scan%s%s. If the image looks wrong, set quad views to off and send the newest "
                 "x64\\qvfr\\logs\\qvfr_*.log to the mod's author.",
                 file.c_str(), why, off.empty() ? "" : "; off: ", off.c_str());
}

void IdentifyExe() {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const fs::path path = exe;
    const std::string file = Narrow(path.filename().wstring());
    std::error_code ec;
    const uint64_t size = fs::file_size(path, ec);
    auto dos = (const IMAGE_DOS_HEADER*)g_base;
    auto nt = (const IMAGE_NT_HEADERS64*)(g_base + dos->e_lfanew);
    const double t0 = NowMs();
    g_sha = sysinfo::HashFile(path, BCRYPT_SHA256_ALGORITHM);
    const double shaMs = NowMs() - t0;
    const std::string version = sysinfo::Version(path);
    const resolve::KnownBuild* known = resolve::FindKnownBuild(g_sha);
    Log("Resolve: %s version %s, %llu B, PE TimeDateStamp 0x%08X, SHA256 %s (%s)", file.c_str(),
        version.empty() ? "?" : version.c_str(), (unsigned long long)size, (unsigned)nt->FileHeader.TimeDateStamp,
        g_sha.c_str(), known ? "a build in the mod's table" : "not in the mod's table");
    g_state = ModuleDir() / L"qvfr" / L"unverified_builds.ini";

    std::string failList = Cfg().resolveFail;
    bool clearState = false;
    if (Cfg().resolveTest) {
        const int i = NextTestScenario(), n = (int)std::size(kTestScenarios);
        failList = kTestScenarios[i].fail;
        clearState = i == 0;
        Log("Resolve: [debug] resolve_test=1: scenario %d of %d: %s (the next start runs scenario %d)", i + 1, n,
            kTestScenarios[i].name, (i + 1) % n + 1);
        diag::Set("Scan test", "scenario " + std::to_string(i + 1) + " of " + std::to_string(n) + ": " +
                                   kTestScenarios[i].name);
    } else if (!failList.empty()) {
        Log("Resolve: [debug] resolve_fail=%s", failList.c_str());
    }
    std::vector<Id> fail;
    ParseFail(failList, fail);
    const bool table = Cfg().resolveTable && !Cfg().resolveTest && failList.empty();
    if (known && table)
        TableValues(file, known, shaMs);
    else
        ScanValues(file, known, fail, clearState, !known && table);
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

bool Ready(Module m) { return g_engine && (int)m < resolve::kModules && g_ready[(int)m]; }

std::string Lacks(Module m) {
    if (!g_engine) return g_offWhy;
    return (int)m < resolve::kModules ? g_lacks[(int)m] : "?";
}

bool Unverified() { return g_unverified; }

void CheckFailed(const char* check, const char* why) {
    if (!g_unverified || g_checkFailed.exchange(true)) return;
    StateSet(L"failed", std::string(check) + ": " + why);
    Log("ERROR: Resolve: the %s check failed on this unverified build (%s); remembered: later starts keep the engine "
        "hooks off on this build",
        check, why);
    diag::Report(diag::Level::Serious, "exe-check",
                 "On this game build, which the mod was not checked on, the mod found the game's rendering different "
                 "from what it expects (%s). Quad views fall back for this session and stay off on this build from the "
                 "next start; look for a mod update.",
                 check);
}

bool ForcedCheck(const char* name) { return std::find(g_checks.begin(), g_checks.end(), name) != g_checks.end(); }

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
    ctxhooks::OnAllSwitched(false);  // before g_m: context_hooks.cpp takes its own lock first, then this one
    std::lock_guard lock(g_m);
    if (g_targets.empty()) return;
    MH_STATUS st = MH_DisableHook(MH_ALL_HOOKS);
    Log("Hooks: %zu hooks disabled (%s)", g_targets.size(), MH_StatusToString(st));
}

void EnableAll() {
    if (!g_mhOk) return;
    {
        std::lock_guard lock(g_m);
        if (g_targets.empty()) return;
        MH_STATUS st = MH_EnableHook(MH_ALL_HOOKS);
        Log("Hooks: %zu hooks enabled again (%s)", g_targets.size(), MH_StatusToString(st));
    }
    ctxhooks::OnAllSwitched(true);
}

}  // namespace qvfr::hooks
