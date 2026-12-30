// Render thread core isolation (cpu_isolation.h) on this process and thread: what it sets, that turning it off takes it
// back, and that CPU sets or an affinity someone else set stay as they are.

#include "cpu_isolation.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <set>
#include <utility>
#include <vector>

#include "xr_smoke.h"

namespace {

using Ids = std::vector<ULONG>;

int g_failures = 0;

void Check(bool ok, const char* what) {
    printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}

Ids ProcessSets() {
    ULONG n = 0;
    GetProcessDefaultCpuSets(GetCurrentProcess(), nullptr, 0, &n);
    Ids ids(n);
    if (n) GetProcessDefaultCpuSets(GetCurrentProcess(), ids.data(), n, &n);
    std::sort(ids.begin(), ids.end());
    return ids;
}

Ids ThreadSets() {
    ULONG n = 0;
    GetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0, &n);
    Ids ids(n);
    if (n) GetThreadSelectedCpuSets(GetCurrentThread(), ids.data(), n, &n);
    std::sort(ids.begin(), ids.end());
    return ids;
}

// Every CPU set of the system, and the number of physical cores.
Ids SystemSets(size_t& cores) {
    ULONG bytes = 0;
    GetSystemCpuSetInformation(nullptr, 0, &bytes, GetCurrentProcess(), 0);
    std::vector<BYTE> buf(bytes);
    Ids ids;
    std::set<std::pair<WORD, BYTE>> seen;
    if (bytes && GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf.data()), bytes, &bytes,
                                            GetCurrentProcess(), 0)) {
        for (ULONG at = 0; at < bytes;) {
            const auto* info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buf.data() + at);
            if (!info->Size) break;
            if (info->Type == CpuSetInformation) {
                ids.push_back(info->CpuSet.Id);
                seen.insert({info->CpuSet.Group, info->CpuSet.CoreIndex});
            }
            at += info->Size;
        }
    }
    cores = seen.size();
    std::sort(ids.begin(), ids.end());
    return ids;
}

}  // namespace

int RunCpuIsolation() {
    namespace iso = qvfr::cpu_isolation;
    const HANDLE process = GetCurrentProcess(), thread = GetCurrentThread();
    size_t cores = 0;
    const Ids all = SystemSets(cores);
    DWORD_PTR mask = 0, system = 0;
    GetProcessAffinityMask(process, &mask, &system);
    printf("CPU isolation: %zu physical cores, %zu logical processors\n", cores, all.size());
    if (all.size() < 2 || mask != system || !ProcessSets().empty() || !ThreadSets().empty()) {
        printf("CPU isolation test skipped: one processor, or this process's cores are limited already\n");
        return 0;
    }

    iso::Sync(false);
    Check(ProcessSets().empty() && ThreadSets().empty(), "off from the start sets nothing");

    iso::Sync(true);
    const Ids others = ProcessSets(), own = ThreadSets();
    if (cores >= 6) {
        Ids both;
        std::merge(others.begin(), others.end(), own.begin(), own.end(), std::back_inserter(both));
        Check(!own.empty() && !others.empty(), "on: the render thread and the process have CPU sets");
        Check(both == all, "... which together are every processor, none in both");
    } else {
        Check(own.empty() && others.empty(), "fewer than 6 cores: nothing set");
    }
    iso::Sync(false);
    Check(ProcessSets().empty() && ThreadSets().empty(), "off takes both back");
    iso::Sync(true);
    iso::OnShutdown();
    Check(ProcessSets().empty() && ThreadSets().empty(), "the session's end takes both back");

    const Ids first{all.front()};
    SetProcessDefaultCpuSets(process, first.data(), 1);
    iso::Sync(true);
    Check(ProcessSets() == first && ThreadSets().empty(), "the process's own CPU sets: left off");
    iso::Sync(false);
    Check(ProcessSets() == first, "... and they stay after off");
    iso::Sync(true);
    iso::OnShutdown();
    Check(ProcessSets() == first, "... and after the session's end");
    SetProcessDefaultCpuSets(process, nullptr, 0);

    SetThreadSelectedCpuSets(thread, first.data(), 1);
    iso::Sync(true);
    Check(ThreadSets() == first && ProcessSets().empty(), "the render thread's own CPU sets: left off");
    iso::Sync(false);
    Check(ThreadSets() == first, "... and they stay after off");
    SetThreadSelectedCpuSets(thread, nullptr, 0);

    if (mask & (mask - 1)) {
        const DWORD_PTR narrow = mask & (mask - 1);  // without the lowest processor
        SetProcessAffinityMask(process, narrow);
        iso::Sync(true);
        DWORD_PTR now = 0;
        GetProcessAffinityMask(process, &now, &system);
        Check(ProcessSets().empty() && ThreadSets().empty() && now == narrow, "a limited affinity: left off, kept");
        iso::Sync(false);
        SetProcessAffinityMask(process, mask);
    }

    iso::Sync(true);
    Check(ProcessSets().empty() == (cores < 6), "with the limits gone it turns on again");
    iso::OnShutdown();
    printf("%s (%d failures)\n", g_failures ? "CPU isolation test FAILED" : "CPU isolation test OK", g_failures);
    return g_failures ? 1 : 0;
}
