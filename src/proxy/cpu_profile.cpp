// Sampling CPU profiler (cpu_profile.h).
#include "cpu_profile.h"

#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common.h"

namespace qvfr::cpu_profile {

namespace {

constexpr size_t kStackCopy = 64 * 1024;  // the top of a stack copied per sample
constexpr int kMaxFrames = 48;
constexpr size_t kMaxThreads = 8;
constexpr DWORD kRankMs = 150;  // how long the threads' load is watched to pick the busiest
constexpr size_t kTopFunctions = 25;
constexpr size_t kTopModules = 10;

int64_t Qpc() {
    LARGE_INTEGER q{};
    QueryPerformanceCounter(&q);
    return q.QuadPart;
}

double QpcMs(int64_t ticks) {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return 1000.0 * (double)ticks / (double)f.QuadPart;
}

struct Module {
    HMODULE ref = nullptr;
    uint64_t base = 0, end = 0;
    std::string name;
    std::wstring path;
    const RUNTIME_FUNCTION* table = nullptr;  // sorted by start
    size_t count = 0;
    std::vector<std::pair<uint32_t, std::string>> exports;  // code by RVA, sorted
};

// The modules the samples fall in. Each stays referenced until the end of the report, so its tables stay readable when
// the game frees it meanwhile.
class Modules {
public:
    Modules() = default;
    Modules(const Modules&) = delete;
    Modules& operator=(const Modules&) = delete;
    ~Modules() {
        for (auto& [base, m] : m_byBase) FreeLibrary(m.ref);
    }

    const Module* Of(uint64_t address) {
        auto it = m_byBase.upper_bound(address);
        if (it != m_byBase.begin() && address < std::prev(it)->second.end) return &std::prev(it)->second;
        HMODULE h = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(address), &h))
            return nullptr;
        const auto [added, isNew] = m_byBase.try_emplace(reinterpret_cast<uint64_t>(h));
        if (isNew) Read(h, added->second);
        else FreeLibrary(h);
        return &added->second;
    }

    // The start of the function by the unwind data. A function that uses no stack has none, and code outside every module
    // neither: the address itself.
    uint64_t UnwindStart(uint64_t address) {
        const Module* m = Of(address);
        if (!m) {
            DWORD64 imageBase = 0;
            const PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(address, &imageBase, nullptr);
            return f ? imageBase + f->BeginAddress : address;
        }
        const uint32_t rva = (uint32_t)(address - m->base);
        const RUNTIME_FUNCTION* f = EntryFrom(*m, rva);
        return f != m->table + m->count && rva >= f->BeginAddress ? m->base + Primary(*m, f)->BeginAddress : address;
    }

    // UnwindStart, and for a function without unwind data the nearest export before it, else the end of the entry before
    // it (several such functions in a row count as one).
    uint64_t FunctionStart(uint64_t address) {
        const Module* m = Of(address);
        const uint64_t start = UnwindStart(address);
        if (!m || start != address) return start;
        const uint32_t rva = (uint32_t)(address - m->base);
        const RUNTIME_FUNCTION* f = EntryFrom(*m, rva);
        if (f != m->table + m->count && rva >= f->BeginAddress) return start;
        const uint32_t gap = f == m->table ? 0 : (f - 1)->EndAddress;
        const auto after = std::upper_bound(m->exports.begin(), m->exports.end(), rva,
                                            [](uint32_t r, const auto& e) { return r < e.first; });
        if (after != m->exports.begin() && std::prev(after)->first >= gap) return m->base + std::prev(after)->first;
        const uint32_t aligned = (gap + 15) & ~15u;
        return gap && aligned <= rva ? m->base + aligned : address;
    }

    // The export that starts exactly there, or nullptr: code behind an export may be another function.
    const std::string* ExportAt(uint64_t start) {
        const Module* m = Of(start);
        if (!m) return nullptr;
        const uint32_t rva = (uint32_t)(start - m->base);
        const auto it = std::lower_bound(m->exports.begin(), m->exports.end(), rva,
                                         [](const auto& e, uint32_t r) { return e.first < r; });
        return it != m->exports.end() && it->first == rva ? &it->second : nullptr;
    }

private:
    // The first entry that ends after the RVA.
    static const RUNTIME_FUNCTION* EntryFrom(const Module& m, uint32_t rva) {
        return std::upper_bound(m.table, m.table + m.count, rva,
                                [](uint32_t r, const RUNTIME_FUNCTION& e) { return r < e.EndAddress; });
    }

    // A part of a function split by the compiler chains to the function's first entry.
    static const RUNTIME_FUNCTION* Primary(const Module& m, const RUNTIME_FUNCTION* f) {
        for (int i = 0; i < 32 && !(f->UnwindData & 1); ++i) {
            const auto* info = reinterpret_cast<const uint8_t*>(m.base + f->UnwindData);
            if (!((info[0] >> 3) & UNW_FLAG_CHAININFO)) break;
            f = reinterpret_cast<const RUNTIME_FUNCTION*>(info + 4 + ((info[2] + 1) & ~1) * 2);
        }
        return f;
    }

    static void Read(HMODULE h, Module& m) {
        m.ref = h;
        m.base = reinterpret_cast<uint64_t>(h);
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(h, path, MAX_PATH);
        m.path = path;
        m.name = Narrow(fs::path(path).filename().wstring());
        const auto* image = reinterpret_cast<const uint8_t*>(h);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
            image + reinterpret_cast<const IMAGE_DOS_HEADER*>(image)->e_lfanew);
        m.end = m.base + nt->OptionalHeader.SizeOfImage;
        const IMAGE_DATA_DIRECTORY& unwind = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        if (unwind.VirtualAddress) {
            m.table = reinterpret_cast<const RUNTIME_FUNCTION*>(image + unwind.VirtualAddress);
            m.count = unwind.Size / sizeof(RUNTIME_FUNCTION);
        }
        const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (!dir.VirtualAddress || !dir.Size) return;
        const auto* ex = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(image + dir.VirtualAddress);
        const auto* functions = reinterpret_cast<const uint32_t*>(image + ex->AddressOfFunctions);
        const auto* names = reinterpret_cast<const uint32_t*>(image + ex->AddressOfNames);
        const auto* ordinals = reinterpret_cast<const uint16_t*>(image + ex->AddressOfNameOrdinals);
        for (DWORD i = 0; i < ex->NumberOfNames; ++i) {
            const uint32_t rva = functions[ordinals[i]];
            if (rva >= dir.VirtualAddress && rva < dir.VirtualAddress + dir.Size) continue;  // forwarded to another DLL
            m.exports.emplace_back(rva, reinterpret_cast<const char*>(image + names[i]));
        }
        std::sort(m.exports.begin(), m.exports.end());
    }

    std::map<uint64_t, Module> m_byBase;
};

// Function names from PDBs, with a DbgHelp session of its own beside the game's.
class Symbols {
public:
    Symbols() {
        m_dll = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m_dll) return;
        auto get = [&](auto& f, const char* name) {
            f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(reinterpret_cast<void*>(GetProcAddress(m_dll, name)));
            return f != nullptr;
        };
        if (!get(m_getOptions, "SymGetOptions") || !get(m_setOptions, "SymSetOptions") || !get(m_init, "SymInitializeW") ||
            !get(m_cleanup, "SymCleanup") || !get(m_load, "SymLoadModuleExW") || !get(m_info, "SymGetModuleInfoW64") ||
            !get(m_fromAddr, "SymFromAddrW"))
            return;
        m_oldOptions = m_getOptions();  // one set for the whole process
        m_setOptions(SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
        m_ready = m_init(Session(), (ModuleDir().wstring() + L";" + BaseDir().wstring()).c_str(), FALSE) != FALSE;
        if (!m_ready) m_setOptions(m_oldOptions);
    }
    Symbols(const Symbols&) = delete;
    Symbols& operator=(const Symbols&) = delete;
    ~Symbols() {
        if (m_ready) {
            m_cleanup(Session());
            m_setOptions(m_oldOptions);
        }
        if (m_dll) FreeLibrary(m_dll);
    }

    // The function that contains the address, by the module's PDB; false without one.
    bool Find(const Module& m, uint64_t address, uint64_t& start, std::string& name) {
        if (!m_ready) return false;
        const auto [it, isNew] = m_hasPdb.try_emplace(m.base, false);
        if (isNew) {
            m_load(Session(), nullptr, m.path.c_str(), nullptr, m.base, (DWORD)(m.end - m.base), nullptr, 0);
            IMAGEHLP_MODULEW64 info{};
            info.SizeOfStruct = sizeof(info);
            it->second = m_info(Session(), m.base, &info) && info.SymType == SymPdb;
        }
        if (!it->second) return false;
        alignas(SYMBOL_INFOW) uint8_t buf[sizeof(SYMBOL_INFOW) + 512 * sizeof(wchar_t)] = {};
        auto* symbol = reinterpret_cast<SYMBOL_INFOW*>(buf);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFOW);
        symbol->MaxNameLen = 511;
        DWORD64 offset = 0;
        if (!m_fromAddr(Session(), address, &offset, symbol) || !symbol->Name[0]) return false;
        start = address - offset;
        name = Narrow(symbol->Name);
        return true;
    }

private:
    HANDLE Session() const { return const_cast<Symbols*>(this); }  // any unique value

    HMODULE m_dll = nullptr;
    decltype(&SymGetOptions) m_getOptions = nullptr;
    decltype(&SymSetOptions) m_setOptions = nullptr;
    decltype(&SymInitializeW) m_init = nullptr;
    decltype(&SymCleanup) m_cleanup = nullptr;
    decltype(&SymLoadModuleExW) m_load = nullptr;
    decltype(&SymGetModuleInfoW64) m_info = nullptr;
    decltype(&SymFromAddrW) m_fromAddr = nullptr;
    DWORD m_oldOptions = 0;
    bool m_ready = false;
    std::unordered_map<uint64_t, bool> m_hasPdb;
};

using Counts = std::unordered_map<uint64_t, uint32_t>;  // UnwindStart -> samples

struct Target {
    DWORD tid = 0;
    HANDLE handle = nullptr;
    bool render = false;
    uint64_t rankCycles = 0;  // used while the threads were ranked
    uint64_t cpu0 = 0;  // 100 ns
    uint32_t samples = 0, running = 0, blocked = 0, unreadable = 0;
    uint32_t pauses = 0;
    int64_t pausedTicks = 0;
    Counts self, total;
};

uint64_t ThreadCpu100ns(HANDLE h) {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetThreadTimes(h, &created, &exited, &kernel, &user)) return 0;
    auto value = [](const FILETIME& t) { return ((uint64_t)t.dwHighDateTime << 32) | t.dwLowDateTime; };
    return value(kernel) + value(user);
}

std::string ThreadName(HANDLE h) {
    static const auto get = reinterpret_cast<HRESULT(WINAPI*)(HANDLE, PWSTR*)>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription")));
    PWSTR text = nullptr;
    if (!get || FAILED(get(h, &text)) || !text) return {};
    std::string name = Narrow(text);
    LocalFree(text);
    return name;
}

struct Snapshot {
    CONTEXT context;
    uint64_t rsp;
    size_t size;
};

// The thread is paused only here. Nothing in between may take a lock, the heap's and the loader's included: the paused
// thread may hold it.
bool Copy(Target& t, std::vector<uint8_t>& stack, Snapshot& s) {
    s.context.ContextFlags = CONTEXT_FULL;
    s.size = 0;
    const int64_t t0 = Qpc();
    if (SuspendThread(t.handle) == (DWORD)-1) return false;
    bool ok = GetThreadContext(t.handle, &s.context) != FALSE;
    if (ok) {
        s.rsp = s.context.Rsp;
        MEMORY_BASIC_INFORMATION region{};
        ok = VirtualQuery(reinterpret_cast<void*>(s.rsp), &region, sizeof(region)) && region.State == MEM_COMMIT;
        if (ok) {
            const uint64_t end = reinterpret_cast<uint64_t>(region.BaseAddress) + region.RegionSize;
            const size_t size = (size_t)std::min<uint64_t>(stack.size(), end - s.rsp);
            ok = ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(s.rsp), stack.data(), size, &s.size) &&
                 s.size == size;
        }
    }
    ResumeThread(t.handle);
    t.pausedTicks += Qpc() - t0;
    ++t.pauses;
    return ok;
}

// Unwinds in the copy: registers that point into the thread's stack are moved to it. A stack that cannot be read ends the
// walk.
int Walk(const Snapshot& s, const uint8_t* stack, uint64_t (&frames)[kMaxFrames]) {
    static constexpr DWORD64 CONTEXT::*kKept[] = {&CONTEXT::Rbx, &CONTEXT::Rbp, &CONTEXT::Rsi, &CONTEXT::Rdi,
                                                  &CONTEXT::R12, &CONTEXT::R13, &CONTEXT::R14, &CONTEXT::R15};
    int n = 0;
    __try {
        CONTEXT c = s.context;
        const uint64_t begin = reinterpret_cast<uint64_t>(stack), end = begin + s.size;
        frames[n++] = c.Rip;
        c.Rsp = begin;
        while (n < kMaxFrames) {
            for (auto r : kKept)
                if (c.*r >= s.rsp && c.*r < s.rsp + s.size) c.*r += begin - s.rsp;
            DWORD64 imageBase = 0;
            if (const PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &imageBase, nullptr)) {
                void* handlerData = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, c.Rip, f, &c, &handlerData, &establisher, nullptr);
            } else {
                if (c.Rsp < begin || c.Rsp + 8 > end) break;
                c.Rip = *reinterpret_cast<const DWORD64*>(c.Rsp);
                c.Rsp += 8;
            }
            if (!c.Rip || c.Rsp < begin || c.Rsp >= end) break;
            frames[n++] = c.Rip - 1;  // inside the call, not after it
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

// The thread sits in a system call that waits.
bool IsWait(Modules& modules, uint64_t start) {
    const Module* m = modules.Of(start);
    if (!m || (_stricmp(m->name.c_str(), "ntdll.dll") && _stricmp(m->name.c_str(), "win32u.dll"))) return false;
    const std::string* name = modules.ExportAt(start);
    if (!name || (!name->starts_with("Nt") && !name->starts_with("Zw"))) return false;
    for (const char* part : {"Wait", "DelayExecution", "RemoveIoCompletion", "UserGetMessage"})
        if (name->find(part) != std::string::npos) return true;
    return false;
}

// The render thread and the busiest others.
std::vector<Target> PickThreads(DWORD renderTid, HANDLE stop) {
    std::vector<Target> all;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return all;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
        const HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
                                    te.th32ThreadID);
        if (!h) continue;
        Target t;
        t.tid = te.th32ThreadID;
        t.handle = h;
        t.render = t.tid == renderTid;
        QueryThreadCycleTime(h, &t.rankCycles);
        all.push_back(std::move(t));
    }
    CloseHandle(snap);
    WaitForSingleObject(stop, kRankMs);
    for (Target& t : all) {
        ULONG64 cycles = 0;
        t.rankCycles = QueryThreadCycleTime(t.handle, &cycles) ? cycles - t.rankCycles : 0;
    }
    std::sort(all.begin(), all.end(), [](const Target& a, const Target& b) {
        return a.render != b.render ? a.render : a.rankCycles > b.rankCycles;
    });
    while (all.size() > kMaxThreads || (!all.empty() && !all.back().render && !all.back().rankCycles)) {
        CloseHandle(all.back().handle);
        all.pop_back();
    }
    return all;
}

void SampleOnce(Target& t, Modules& modules, std::unordered_map<uint64_t, bool>& waits, std::vector<uint8_t>& stack) {
    ++t.samples;
    Snapshot s;
    if (!Copy(t, stack, s)) {
        ++t.unreadable;
        return;
    }
    uint64_t frames[kMaxFrames];
    const int n = Walk(s, stack.data(), frames);
    if (!n) {
        ++t.unreadable;
        return;
    }
    uint64_t starts[kMaxFrames];
    int unique = 0;
    for (int i = 0; i < n; ++i) {
        const uint64_t start = modules.UnwindStart(frames[i]);
        if (std::find(starts, starts + unique, start) == starts + unique) starts[unique++] = start;
    }
    const auto [wait, isNew] = waits.try_emplace(starts[0], false);
    if (isNew) wait->second = IsWait(modules, modules.FunctionStart(starts[0]));
    if (wait->second) {
        ++t.blocked;
        return;
    }
    ++t.running;
    ++t.self[starts[0]];
    for (int i = 0; i < unique; ++i) ++t.total[starts[i]];
}

template <class Map>
auto Top(const Map& counts, size_t limit) {
    std::vector<std::pair<typename Map::key_type, uint32_t>> v(counts.begin(), counts.end());
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    if (v.size() > limit) v.resize(limit);
    return v;
}

void WriteReport(const std::vector<Target>& targets, Modules& modules, double seconds, const fs::path& path) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    FILE* f = _wfopen(path.c_str(), L"w");
    if (!f) {
        Log("CPU profile: %s could not be written", Narrow(path.wstring()).c_str());
        return;
    }
    Symbols symbols;
    std::unordered_map<uint64_t, std::string> names;  // by the function's start
    // The samples per function, named.
    auto byFunction = [&](const Counts& counts) {
        Counts functions;
        for (const auto& [address, n] : counts) {
            const Module* m = modules.Of(address);
            uint64_t start = 0;
            std::string name;
            if (!m || !symbols.Find(*m, address, start, name)) {
                start = modules.FunctionStart(address);
                char s[64];
                snprintf(s, sizeof(s), "+0x%llx", (unsigned long long)(m ? start - m->base : start));
                const std::string* exported = modules.ExportAt(start);
                name = !m ? std::string("?") + s : m->name + (exported ? "!" + *exported : s);
            } else {
                name = m->name + "!" + name;
            }
            names.try_emplace(start, std::move(name));
            functions[start] += n;
        }
        return functions;
    };

    uint32_t rounds = 0;
    for (const Target& t : targets) rounds = std::max(rounds, t.samples);
    fprintf(f,
            "ams2-qvfr CPU profile: %.1f s, a sample every %.2f ms per thread. 'Of a core' is the thread's CPU time.\n"
            "Samples in a waiting system call are counted apart. The rest: Self, where the thread was running; Total, in the\n"
            "function or anything it called (once per sample), as shares of the running samples.\n"
            "'Paused' is what the profiler cost the thread.\n",
            seconds, rounds ? seconds * 1000 / rounds : 0.0);
    for (const Target& t : targets) {
        const std::string name = ThreadName(t.handle);
        const double load = seconds > 0 ? 100.0 * (double)(ThreadCpu100ns(t.handle) - t.cpu0) / (seconds * 1e7) : 0;
        const double pausedMs = QpcMs(t.pausedTicks);
        fprintf(f, "\nThread %lu%s%s%s%s: %.0f%% of a core (%u samples: %u running, %u waiting, %u unreadable), ", t.tid,
                t.render ? " (render)" : "", name.empty() ? "" : " \"", name.c_str(), name.empty() ? "" : "\"", load,
                t.samples, t.running, t.blocked, t.unreadable);
        fprintf(f, "paused %.1f us per sample, %.2f%% of the time\n", t.pauses ? pausedMs * 1000 / t.pauses : 0.0,
                seconds > 0 ? pausedMs / (seconds * 10) : 0.0);
        if (!t.running) continue;
        auto percent = [&](uint32_t n) { return 100.0 * n / t.running; };
        std::map<std::string, uint32_t> byModule;
        for (const auto& [start, n] : t.self) {
            const Module* m = modules.Of(start);
            byModule[m ? m->name : "?"] += n;
        }
        fprintf(f, "  By module (self):");
        const char* comma = "";
        for (const auto& [module, n] : Top(byModule, kTopModules)) {
            fprintf(f, "%s %s %.1f%%", comma, module.c_str(), percent(n));
            comma = ",";
        }
        fprintf(f, "\n  Self time:\n");
        for (const auto& [start, n] : Top(byFunction(t.self), kTopFunctions))
            fprintf(f, "    %5.1f%%  %s\n", percent(n), names[start].c_str());
        fprintf(f, "  Total time:\n");
        for (const auto& [start, n] : Top(byFunction(t.total), kTopFunctions))
            fprintf(f, "    %5.1f%%  %s\n", percent(n), names[start].c_str());
    }
    fclose(f);
    Log("CPU profile: %.1f s of %zu threads saved to %s", seconds, targets.size(), Narrow(path.wstring()).c_str());
}

void Capture(DWORD renderTid, float seconds, const fs::path& path, HANDLE stop, const std::atomic<bool>& awaited, bool beep) {
    if (beep) Beep(880, 100);
    // Above the game's threads, so that it is not itself held up while it has one of them paused.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    std::vector<Target> targets = PickThreads(renderTid, stop);
    Log("CPU profile: %zu threads for %.0f s, a sample about every %lu ms (render thread %lu)", targets.size(), seconds, kSampleMs,
        renderTid);
    Modules modules;
    std::unordered_map<uint64_t, bool> waits;
    std::vector<uint8_t> stack(kStackCopy);
    // Its own timer: timeBeginPeriod would also change the game's sleeps.
    const HANDLE timer =
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    for (Target& t : targets) t.cpu0 = ThreadCpu100ns(t.handle);
    // Random intervals, every moment as likely as the next: Windows wakes threads that sleep at the interrupt of this timer,
    // and a steady interval would see them at the same moments of their work every time.
    std::minstd_rand random(GetTickCount());
    std::exponential_distribution<double> interval(1.0 / kSampleMs);
    const double t0 = NowMs();
    while (NowMs() - t0 < seconds * 1000.0) {
        DWORD wait;
        if (timer) {
            LARGE_INTEGER due{};
            due.QuadPart = -(LONGLONG)(std::min(interval(random), 5.0 * kSampleMs) * 10000);
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            const HANDLE handles[] = {stop, timer};
            wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        } else {
            wait = WaitForSingleObject(stop, kSampleMs);
        }
        if (wait == WAIT_OBJECT_0) break;
        for (Target& t : targets) SampleOnce(t, modules, waits, stack);
    }
    const double took = (NowMs() - t0) / 1000;
    if (timer) CloseHandle(timer);
    // Below the game's threads, unless one of them waits for the report: with every core busy it would wait for long.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    if (awaited) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    WriteReport(targets, modules, took, path);
    for (Target& t : targets) CloseHandle(t.handle);
    if (beep) {
        Beep(1320, 80);
        Beep(1320, 80);
    }
}

struct State {
    std::mutex mutex;
    std::thread worker;
    std::atomic<bool> running{false};
    std::atomic<bool> awaited{false};  // Wait() is waiting for the report
    const HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    // The game may exit without VR_Shutdown, and a thread that was never joined would end the process in std::terminate.
    // At process exit the thread has ended already, so this does not wait.
    ~State() {
        if (worker.joinable()) worker.join();
        CloseHandle(stop);
    }
};
State g_state;
bool g_hotkeyDown = false;

}  // namespace

bool Start(unsigned long renderTid, float seconds, const fs::path& report) {
    std::lock_guard lock(g_state.mutex);
    if (g_state.running) return false;
    if (g_state.worker.joinable()) g_state.worker.join();  // the last capture, finished
    ResetEvent(g_state.stop);
    const fs::path path = report.empty() ? LogDir() / Widen("cpu-profile-" + LocalTimeStamp() + ".txt") : report;
    g_state.running = true;
    g_state.awaited = false;
    g_state.worker = std::thread([=, beep = Cfg().benchBeep] {
        Capture(renderTid, seconds, path, g_state.stop, g_state.awaited, beep);
        g_state.running = false;
    });
    return true;
}

void Wait() {
    std::thread worker;
    {
        std::lock_guard lock(g_state.mutex);
        worker.swap(g_state.worker);
        g_state.awaited = true;
    }
    if (!worker.joinable()) return;
    // Already writing the report; while it samples it keeps its high priority.
    if (GetThreadPriority(worker.native_handle()) == THREAD_PRIORITY_BELOW_NORMAL)
        SetThreadPriority(worker.native_handle(), THREAD_PRIORITY_NORMAL);
    worker.join();
}

void PollHotkey() {
    const Config& c = Cfg();
    const bool down = c.cpuProfileKey && (GetAsyncKeyState(c.cpuProfileKey) & 0x8000) &&
                      (!c.cpuProfileKeyMod || (GetAsyncKeyState(c.cpuProfileKeyMod) & 0x8000));
    if (down && !g_hotkeyDown && !Start(GetCurrentThreadId(), c.cpuProfileDurationS)) {
        SetEvent(g_state.stop);
        Log("CPU profile: ended by the hotkey");
    }
    g_hotkeyDown = down;
}

void OnShutdown() {
    SetEvent(g_state.stop);
    Wait();
}

uint64_t FunctionStart(uint64_t address) {
    Modules modules;
    return modules.FunctionStart(address);
}

}  // namespace qvfr::cpu_profile
