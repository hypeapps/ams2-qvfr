// --cpu-profile: the sampling CPU profiler (cpu_profile.h) on threads of known work:
// - a thread that never waits: its function on top by self time, the caller in the total time;
// - a thread that works and sleeps: the samples show its share of work, and that work on top;
// - a thread that loads and frees a DLL all the time holds the loader's locks when it is paused: the capture must end and
//   every thread must run on;
// - one capture at a time, an early end, and a second capture after it.
#include <windows.h>

#include <atomic>
#include <bit>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include "cpu_profile.h"

namespace {

namespace fs = std::filesystem;
using namespace qvfr;

int g_bad = 0;
std::atomic<bool> g_stop{false};
std::atomic<uint64_t> g_spins{0}, g_loads{0};
std::atomic<uint64_t> g_sink{0};
std::atomic<int64_t> g_workTicks{0}, g_allTicks{0};

int64_t Qpc() {
    LARGE_INTEGER q{};
    QueryPerformanceCounter(&q);
    return q.QuadPart;
}

void Check(bool ok, const char* what) {
    printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_bad;
}

__declspec(noinline) uint64_t BusyLeaf(uint64_t x) {
    for (int i = 0; i < 100000; ++i) x = x * 6364136223846793005ull + 1442695040888963407ull;
    return x;
}

__declspec(noinline) void BusyOuter() {
    uint64_t x = 1;
    while (!g_stop) {
        x = BusyLeaf(x);
        ++g_spins;
    }
    g_sink += x;
}

__declspec(noinline) void WorkAndSleep() {
    uint64_t x = 3;
    for (int64_t t0 = Qpc(); !g_stop;) {
        for (int i = 0; i < 40; ++i) x = BusyLeaf(x);
        const int64_t t1 = Qpc();
        Sleep(5);
        const int64_t t2 = Qpc();
        g_workTicks += t1 - t0;
        g_allTicks += t2 - t0;
        t0 = t2;
    }
    g_sink += x;
}

void LoadAndFree() {
    while (!g_stop) {
        if (const HMODULE m = LoadLibraryExW(L"cabinet.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) FreeLibrary(m);
        ++g_loads;
    }
}

// The processors this process may use.
int Processors() {
    DWORD_PTR process = 0, system = 0;
    return GetProcessAffinityMask(GetCurrentProcess(), &process, &system) ? std::popcount((uint64_t)process) : 0;
}

std::string ReadAll(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

// The part of the report about one thread.
std::string Section(const std::string& report, DWORD tid) {
    const size_t at = report.find("\nThread " + std::to_string(tid));
    if (at == std::string::npos) return {};
    return report.substr(at + 1, report.find("\nThread ", at + 1) - at);
}

std::string LineAfter(const std::string& text, const char* title) {
    size_t at = text.find(title);
    if (at == std::string::npos || (at = text.find('\n', at)) == std::string::npos) return {};
    return text.substr(at + 1, text.find('\n', at + 1) - at - 1);
}

// The report names a function by the test's PDB, or without it by its offset.
bool Names(const std::string& text, const char* name, void* function) {
    char offset[32];
    snprintf(offset, sizeof(offset), "+0x%llx",
             (unsigned long long)(cpu_profile::FunctionStart(reinterpret_cast<uint64_t>(function)) -
                                  reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr))));
    return text.find(name) != std::string::npos || text.find(offset) != std::string::npos;
}

}  // namespace

int RunCpuProfile(const fs::path& home) {
    printf("Sampling CPU profiler\n");
    const fs::path file = home / L"cpu-profile-test.txt", second = home / L"cpu-profile-test2.txt";
    std::error_code ec;
    fs::remove(file, ec);
    fs::remove(second, ec);
    // A paused thread that is never resumed would hang the test.
    std::thread([] {
        Sleep(60000);
        printf("  FAIL: no end after 60 s\n");
        fflush(stdout);
        TerminateProcess(GetCurrentProcess(), 3);
    }).detach();

    std::thread busy(BusyOuter), sleeper(WorkAndSleep), loader(LoadAndFree);
    const DWORD busyId = GetThreadId(busy.native_handle()), sleeperId = GetThreadId(sleeper.native_handle()),
                loaderId = GetThreadId(loader.native_handle());

    Check(cpu_profile::Start(busyId, 4.0f, file), "a capture starts");
    Check(!cpu_profile::Start(busyId, 1.0f, second), "only one at a time");
    cpu_profile::Wait();
    const uint64_t spins = g_spins, loads = g_loads;
    Sleep(200);
    Check(g_spins > spins && g_loads > loads, "the threads run on after it");

    const std::string report = ReadAll(file);
    const std::string render = Section(report, busyId), slept = Section(report, sleeperId), loaded = Section(report, loaderId);
    printf("%s\n", report.substr(0, report.find("\n  Total time:")).c_str());
    Check(render.find("(render)") != std::string::npos, "the render thread is marked");
    Check(Names(LineAfter(render, "Self time:"), "BusyLeaf", reinterpret_cast<void*>(&BusyLeaf)),
          "the busy thread's function is on top by self time");
    const size_t total = render.find("Total time:");
    Check(total != std::string::npos && Names(render.substr(total), "BusyOuter", reinterpret_cast<void*>(&BusyOuter)),
          "its caller is in the total time");

    unsigned samples = 0, running = 0, waiting = 0;
    if (const size_t at = slept.find('('); at != std::string::npos)
        (void)sscanf_s(slept.c_str() + at, "(%u samples: %u running, %u waiting", &samples, &running, &waiting);
    const double worked = g_allTicks ? (double)g_workTicks / (double)g_allTicks : 0;
    const double seen = samples ? (double)running / samples : 0;
    printf("  sleeper: %u samples, %u running, %u waiting; at work %.0f%% of the time, in %.0f%% of the samples\n", samples,
           running, waiting, worked * 100, seen * 100);
    // With fewer processors than busy threads the sleeper works between the samples, and hardly any sample sees it.
    if (Processors() >= 4) {
        Check(waiting > 0 && seen > worked * 0.5 && seen < worked * 1.5, "the samples show the share of its time it works");
        Check(Names(LineAfter(slept, "Self time:"), "BusyLeaf", reinterpret_cast<void*>(&BusyLeaf)),
              "the sleeping thread's work is on top, not its sleep");
    } else {
        printf("  skip: the sleeping thread's work needs 4 processors, this has %d\n", Processors());
    }
    Check(!loaded.empty() && loads > 0, "the thread that loads and frees a DLL is in the report");
    Check(loaded.find("ntdll.dll!") != std::string::npos, "system functions are named by their exports");

    Check(cpu_profile::Start(busyId, 30.0f, second), "a second capture starts");
    Sleep(500);
    const ULONGLONG t0 = GetTickCount64();
    cpu_profile::OnShutdown();
    Check(GetTickCount64() - t0 < 10000 && !Section(ReadAll(second), busyId).empty(),
          "the shutdown ends it early, with a report");

    g_stop = true;
    busy.join();
    sleeper.join();
    loader.join();
    printf("CPU profiler: %s\n", g_bad ? "FAILED" : "ok");
    return g_bad ? 1 : 0;
}
