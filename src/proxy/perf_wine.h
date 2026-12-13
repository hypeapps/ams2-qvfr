// The performance overlay's Linux sources under Wine (Proton). There, Windows' performance counters have no processor
// load and no GPU memory, and NVAPI finds no GPU on AMD, so the overlay showed "--". Wine opens host files through
// \\?\unix\, so the processor load comes from the host's /proc/stat and an AMD GPU's load, clock, temperature and video
// memory from amdgpu's files in /sys/class/drm. Each source fills only values the Windows ones left unknown (< 0).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "perf_data.h"

namespace qvfr::perf::wine {

// ntdll exports wine_get_version, or the host's /proc/stat opens. Once per process.
bool Running();

// Each logical processor's load (/proc/stat) since the previous Read; the first one only takes the starting point.
class Cpu {
    std::vector<uint64_t> busy_, total_;  // [0] all processors, [n + 1] cpu n
    bool logged_ = false;

public:
    void Read(Snapshot& v);
};

// The game's GPU among /sys/class/drm/card*: the card with the adapter's PCI vendor and device ID, or the only amdgpu
// card. Its load (gpu_busy_percent), video memory (mem_info_vram_*), and from its hwmon folder the edge temperature
// (temp1_input) and the graphics clock (freq1_input).
class Gpu {
    std::wstring dev_, hwmon_;
    bool tried_ = false;
    void Find(unsigned vendor, unsigned device);

public:
    void Read(Snapshot& v, unsigned vendor, unsigned device);
};

}  // namespace qvfr::perf::wine
