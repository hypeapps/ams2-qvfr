// --perf-wine: the performance overlay's Linux sources under Wine (perf_wine.h). Outside Wine it says so and passes.
// Under Wine it reads twice, a second apart, prints what it found and fails without a processor load from /proc/stat.
// A missing amdgpu card (another GPU, none in a container) is printed, not a failure.
#include <windows.h>

#include <dxgi.h>

#include <cstdio>

#include "perf_wine.h"

int RunPerfWine() {
    using namespace qvfr::perf;
    if (!wine::Running()) {
        printf("perf-wine: not under Wine, nothing to test\n");
        return 0;
    }
    unsigned vendor = 0, device = 0;
    IDXGIFactory1* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    DXGI_ADAPTER_DESC1 desc{};
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapters1(0, &adapter)) &&
        SUCCEEDED(adapter->GetDesc1(&desc))) {
        vendor = desc.VendorId;
        device = desc.DeviceId;
    }
    if (adapter) adapter->Release();
    if (factory) factory->Release();

    wine::Cpu cpu;
    wine::Gpu gpu;
    Snapshot first;
    cpu.Read(first);
    Sleep(1000);
    Snapshot v;
    cpu.Read(v);
    gpu.Read(v, vendor, device);

    printf("perf-wine: adapter %04X:%04X\n", vendor, device);
    printf("perf-wine: processors %.1f%%, %zu logical:", v.cpuLoad, v.cores.size());
    for (const float c : v.cores) printf(" %.0f", c);
    printf("\nperf-wine: GPU load %d%%, clock %d MHz, temperature %d C, video memory %.2f of %.2f GB\n", v.gpuLoad,
           v.gpuClockMhz, v.gpuTempC, v.vramUsedGb, v.vramTotalGb);
    const bool ok = first.cpuLoad < 0 && first.cores.empty() && v.cpuLoad >= 0 && !v.cores.empty();
    printf("perf-wine: %s\n", ok ? "ok" : "FAILED (no processor load from /proc/stat, or one before the second read)");
    return ok ? 0 : 1;
}
