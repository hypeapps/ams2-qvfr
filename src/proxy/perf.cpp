// The performance overlay's measurements: see perf.h.
#include "perf.h"

#include <windows.h>

#include <d3d11.h>
#include <dxgi1_4.h>
#include <nvapi.h>
#include <pdh.h>
#include <pdhmsg.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cwchar>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

#include "common.h"
#include "dlaa.h"
#include "fps_hud.h"
#include "frame.h"
#include "framegen.h"
#include "gpu.h"
#include "modern_vr.h"
#include "panel_input.h"
#include "perf_wine.h"
#include "xr_layer.h"

namespace qvfr::perf {

namespace {

constexpr size_t kRing = 1024;      // frames for the graphs
constexpr int kDrawEveryMs = 100;   // the picture
constexpr int kSystemEveryMs = 1000;
constexpr double kGb = 1073741824.0;

// The ring and the last second's values: the render thread writes, the worker reads.
std::mutex g_m;
Sample g_ring[kRing];
uint64_t g_count = 0;
Snapshot g_second;
LUID g_luid{};
bool g_luidOk = false;
unsigned g_vendorId = 0, g_deviceId = 0;  // the adapter's PCI IDs (its GPU among Linux's under Wine)
double g_vramTotalGb = -1;

// Render thread only.
struct Totals {
    double at = 0;
    frame::Totals frames;
    nr::Totals nr;
    double dlssMs = 0;
    uint64_t dlssFrames = 0;
    uint64_t xrRefreshes = 0, xrRepeated = 0;
    uint64_t fgGame = 0, fgShown = 0;
    modern::Cumulative cum{};
    bool cumOk = false;
};
double g_dlssMs = 0;
uint64_t g_dlssFrames = 0;
// The totals on track for Avg FPS and Dropped: the game submits no eye images in its menus and loading screens.
struct RaceTotals {
    uint64_t intervals = 0;
    double intervalMs = 0;
    uint64_t xrRefreshes = 0, xrRepeated = 0;
    uint64_t cumDropped = 0;
    bool cumValid = false;
};
constexpr int kRaceSettleSec = 3;  // seconds on track that do not count: the stalls right after loading
Totals g_base;         // the second's start
RaceTotals g_race;     // since the overlay opened
int g_raceStreak = 0;  // seconds on track in a row
bool g_on = false;
uint32_t g_adapterGen = 0;

// The worker.
std::thread g_worker;
std::mutex g_wm;
std::condition_variable g_cv;
bool g_stop = false;
bool g_faulted = false;

Totals Take(double now) {
    Totals t;
    t.at = now;
    t.frames = frame::LiveTotals();
    t.nr = nr::LiveTotals();
    t.dlssMs = g_dlssMs;
    t.dlssFrames = g_dlssFrames;
    xrlayer::RepeatedFrames(t.xrRefreshes, t.xrRepeated);
    framegen::Totals(t.fgGame, t.fgShown);
    t.cumOk = modern::GetCumulative(t.cum);
    return t;
}

Snapshot Measure(const Totals& a, const Totals& b, const RaceTotals& race) {
    Snapshot v;
    v.measuring = false;
    const double period = xrlayer::DisplayPeriodMs();
    v.hz = period > 0 ? 1000.0 / period : modern::DisplayHz();
    v.framesPerGameFrame = framegen::FramesPerGameFrame();
    if (const uint64_t n = b.frames.intervals - a.frames.intervals) {
        const double ms = (b.frames.intervalMs - a.frames.intervalMs) / (double)n;
        v.fps = ms > 0 ? 1000.0 / ms : 0;
    }
    if (v.framesPerGameFrame > 1 && b.fgShown > a.fgShown && b.fgGame > a.fgGame && v.fps > 0)
        v.shownFps = v.fps * (double)(b.fgShown - a.fgShown) / (double)(b.fgGame - a.fgGame);
    if (race.intervalMs > 0)
        v.avgFps = 1000.0 * (double)race.intervals / race.intervalMs;
    if (const uint64_t n = b.frames.cpuFrames - a.frames.cpuFrames)
        v.cpuMs = (b.frames.cpuMs - a.frames.cpuMs) / (double)n;
    v.gpuTimingOff = !gpu::Enabled();
    if (const uint64_t n = b.frames.gpuFrames - a.frames.gpuFrames; n && !v.gpuTimingOff)
        v.gpuMs = (b.frames.gpuMs - a.frames.gpuMs) / (double)n;
    // Our OpenXR layer's display times, otherwise SteamVR's counter.
    if (race.xrRefreshes > 0)
        v.dropped = (int64_t)race.xrRepeated;
    else if (race.cumValid)
        v.dropped = (int64_t)race.cumDropped;
    if (const uint64_t n = b.dlssFrames - a.dlssFrames) v.dlssMs = (b.dlssMs - a.dlssMs) / (double)n;
    const NrCost nc = MeasureNr(a.nr, b.nr);
    v.fsr = dlaa::GetUpscalerSwitch() == 1;
    v.dlss5 = nc.valid || (Cfg().dlaa && nr::FinalOn() && !v.fsr);
    if (nc.valid) v.dlss5Ms = nc.totalMs;
    return v;
}

// Every frame between the two totals got eye images from the game.
bool OnTrack(const Totals& a, const Totals& b) {
    const uint64_t n = b.frames.intervals - a.frames.intervals;
    return n && b.frames.cpuFrames - a.frames.cpuFrames == n;
}

void AddRace(RaceTotals& race, const Totals& a, const Totals& b) {
    race.intervals += b.frames.intervals - a.frames.intervals;
    race.intervalMs += b.frames.intervalMs - a.frames.intervalMs;
    if (b.xrRefreshes > a.xrRefreshes) {
        race.xrRefreshes += b.xrRefreshes - a.xrRefreshes;
        race.xrRepeated += b.xrRepeated - a.xrRepeated;
    } else if (a.cumOk && b.cumOk && b.cum.droppedFrames >= a.cum.droppedFrames) {
        race.cumValid = true;
        race.cumDropped += b.cum.droppedFrames - a.cum.droppedFrames;
    }
}

// The game's adapter: its LUID (NVAPI's GPU, Windows' counters) and its video memory.
void NoteAdapter() {
    ID3D11DeviceContext* ctx = gpu::Context();
    if (!ctx || g_adapterGen == gpu::Generation()) return;
    g_adapterGen = gpu::Generation();
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    IDXGIDevice* dxgi = nullptr;
    IDXGIAdapter* adapter = nullptr;
    DXGI_ADAPTER_DESC desc{};
    bool ok = false;
    if (dev && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)))
        ok = SUCCEEDED(adapter->GetDesc(&desc));
    if (adapter) adapter->Release();
    if (dxgi) dxgi->Release();
    if (dev) dev->Release();
    std::lock_guard lock(g_m);
    g_luid = desc.AdapterLuid;
    g_luidOk = ok;
    g_vendorId = desc.VendorId;
    g_deviceId = desc.DeviceId;
    g_vramTotalGb = ok && desc.DedicatedVideoMemory ? desc.DedicatedVideoMemory / kGb : -1;
}

// ---------------------------------------------------------------- the worker

// Windows' performance counters: each logical processor's load and the adapters' dedicated video memory in use.
class Counters {
    PDH_HQUERY query_ = nullptr;
    PDH_HCOUNTER cpu_ = nullptr, vram_ = nullptr;
    bool tried_ = false;

    template <class F>
    static void Each(PDH_HCOUNTER counter, DWORD format, F&& f) {
        DWORD bytes = 0, count = 0;
        if (PdhGetFormattedCounterArrayW(counter, format, &bytes, &count, nullptr) != PDH_MORE_DATA || !bytes) return;
        std::vector<unsigned char> buffer(bytes);
        auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
        if (PdhGetFormattedCounterArrayW(counter, format, &bytes, &count, items) != ERROR_SUCCESS) return;
        for (DWORD i = 0; i < count; ++i)
            if (items[i].szName && (items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA ||
                                    items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA))
                f(items[i].szName, items[i].FmtValue);
    }

    bool Open() {
        if (tried_) return query_ != nullptr;
        tried_ = true;
        if (PdhOpenQueryW(nullptr, 0, &query_) != ERROR_SUCCESS) {
            query_ = nullptr;
            Log("Performance overlay: no Windows performance counters; no processor load and video memory");
            return false;
        }
        if (PdhAddEnglishCounterW(query_, L"\\Processor(*)\\% Processor Time", 0, &cpu_) != ERROR_SUCCESS)
            cpu_ = nullptr;
        if (PdhAddEnglishCounterW(query_, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &vram_) != ERROR_SUCCESS)
            vram_ = nullptr;
        Log("Performance overlay: Windows counters: processor %s, video memory %s", cpu_ ? "yes" : "no",
            vram_ ? "yes" : "no");
        return true;
    }

public:
    ~Counters() {
        if (query_) PdhCloseQuery(query_);
    }

    void Read(Snapshot& v, const LUID& luid, bool haveLuid) {
        if (!Open() || PdhCollectQueryData(query_) != ERROR_SUCCESS) return;
        if (cpu_) {
            Each(cpu_, PDH_FMT_DOUBLE, [&](const wchar_t* name, const PDH_FMT_COUNTERVALUE& value) {
                if (!wcscmp(name, L"_Total")) {
                    v.cpuLoad = value.doubleValue;
                    return;
                }
                wchar_t* end = nullptr;
                const long index = wcstol(name, &end, 10);
                if (end == name || *end || index < 0 || index >= 512) return;
                if (v.cores.size() <= (size_t)index) v.cores.resize((size_t)index + 1, 0.0f);
                v.cores[(size_t)index] = (float)value.doubleValue;
            });
        }
        if (vram_ && haveLuid) {
            wchar_t prefix[48];
            swprintf_s(prefix, L"luid_0x%08X_0x%08X", (unsigned)luid.HighPart, (unsigned)luid.LowPart);
            const size_t n = wcslen(prefix);
            LONGLONG bytes = 0;
            bool found = false;
            Each(vram_, PDH_FMT_LARGE, [&](const wchar_t* name, const PDH_FMT_COUNTERVALUE& value) {
                if (_wcsnicmp(name, prefix, n)) return;
                bytes += value.largeValue;
                found = true;
            });
            if (found) v.vramUsedGb = bytes / kGb;
        }
    }
};

// The GPU (NVAPI), the counters and the memory, once a second; under Wine, Linux's files for what those left unknown.
class System {
    bool nvTried_ = false;
    NvPhysicalGpuHandle gpu_ = nullptr;
    Counters counters_;
    wine::Cpu wineCpu_;
    wine::Gpu wineGpu_;

    // The physical GPU of the game's adapter (by LUID), or the only one.
    void FindGpu(const LUID& want) {
        nvTried_ = true;
        const NvAPI_Status st = NvAPI_Initialize();
        if (st != NVAPI_OK) {
            Log("Performance overlay: NvAPI_Initialize %d; no GPU load, temperature and clock (NVIDIA only)", (int)st);
            return;
        }
        NvPhysicalGpuHandle gpus[NVAPI_MAX_PHYSICAL_GPUS] = {};
        NvU32 count = 0;
        if (NvAPI_EnumPhysicalGPUs(gpus, &count) != NVAPI_OK || !count) return;
        for (NvU32 i = 0; i < count && !gpu_; ++i) {
            NvLogicalGpuHandle logical = nullptr;
            LUID luid{};
            NV_LOGICAL_GPU_DATA data{};
            data.version = NV_LOGICAL_GPU_DATA_VER;
            data.pOSAdapterId = &luid;
            if (NvAPI_GetLogicalGPUFromPhysicalGPU(gpus[i], &logical) == NVAPI_OK &&
                NvAPI_GPU_GetLogicalGpuInfo(logical, &data) == NVAPI_OK && luid.LowPart == want.LowPart &&
                luid.HighPart == want.HighPart)
                gpu_ = gpus[i];
        }
        if (!gpu_ && count == 1) gpu_ = gpus[0];
        NvAPI_ShortString name = {};
        if (gpu_) NvAPI_GPU_GetFullName(gpu_, name);
        Log("Performance overlay: GPU %s", gpu_ ? name : "not found among NVAPI's GPUs (no load, temperature, clock)");
    }

    void ReadGpu(Snapshot& v) {
        if (!gpu_) return;
        NV_GPU_DYNAMIC_PSTATES_INFO_EX p{};
        p.version = NV_GPU_DYNAMIC_PSTATES_INFO_EX_VER;
        if (NvAPI_GPU_GetDynamicPstatesInfoEx(gpu_, &p) == NVAPI_OK && p.utilization[0].bIsPresent)
            v.gpuLoad = (int)p.utilization[0].percentage;  // domain 0: the graphics engine
        NV_GPU_THERMAL_SETTINGS t{};
        t.version = NV_GPU_THERMAL_SETTINGS_VER;
        if (NvAPI_GPU_GetThermalSettings(gpu_, NVAPI_THERMAL_TARGET_ALL, &t) == NVAPI_OK && t.count) {
            v.gpuTempC = t.sensor[0].currentTemp;
            for (NvU32 i = 0; i < t.count && i < NVAPI_MAX_THERMAL_SENSORS_PER_GPU; ++i)
                if (t.sensor[i].target == NVAPI_THERMAL_TARGET_GPU) {
                    v.gpuTempC = t.sensor[i].currentTemp;
                    break;
                }
        }
        NV_GPU_CLOCK_FREQUENCIES c{};
        c.version = NV_GPU_CLOCK_FREQUENCIES_VER;
        c.ClockType = NV_GPU_CLOCK_FREQUENCIES_CURRENT_FREQ;
        if (NvAPI_GPU_GetAllClockFrequencies(gpu_, &c) == NVAPI_OK &&
            c.domain[NVAPI_GPU_PUBLIC_CLOCK_GRAPHICS].bIsPresent)
            v.gpuClockMhz = (int)(c.domain[NVAPI_GPU_PUBLIC_CLOCK_GRAPHICS].frequency / 1000);
    }

public:
    void Read(Snapshot& v) {
        LUID luid{};
        bool haveLuid = false;
        unsigned vendor = 0, device = 0;
        {
            std::lock_guard lock(g_m);
            luid = g_luid;
            haveLuid = g_luidOk;
            vendor = g_vendorId;
            device = g_deviceId;
            v.vramTotalGb = g_vramTotalGb;
        }
        if (!nvTried_ && haveLuid) FindGpu(luid);
        ReadGpu(v);
        counters_.Read(v, luid, haveLuid);
        if (wine::Running()) {
            if (v.cpuLoad < 0 && v.cores.empty()) wineCpu_.Read(v);
            if (haveLuid) wineGpu_.Read(v, vendor, device);
        }
        MEMORYSTATUSEX m{sizeof(m)};
        if (GlobalMemoryStatusEx(&m)) {
            v.ramTotalGb = m.ullTotalPhys / kGb;
            v.ramUsedGb = (m.ullTotalPhys - m.ullAvailPhys) / kGb;
        }
    }
};

// The second's values, the system's, the clock and the frames for the graphs.
Snapshot Compose(const Snapshot& sys) {
    Snapshot v;
    {
        std::lock_guard lock(g_m);
        v = g_second;
        const size_t n = (size_t)(std::min<uint64_t>)(g_count, hud::kGraphFrames);
        v.graph.resize(n);
        for (size_t i = 0; i < n; ++i) v.graph[i] = g_ring[(g_count - n + i) % kRing];
    }
    v.gpuLoad = sys.gpuLoad;
    v.gpuTempC = sys.gpuTempC;
    v.gpuClockMhz = sys.gpuClockMhz;
    v.vramUsedGb = sys.vramUsedGb;
    v.vramTotalGb = sys.vramTotalGb;
    v.cpuLoad = sys.cpuLoad;
    v.cores = sys.cores;
    v.ramUsedGb = sys.ramUsedGb;
    v.ramTotalGb = sys.ramTotalGb;
    wchar_t clock[32] = {};
    if (GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, nullptr, nullptr, clock, 32)) v.clock = clock;
    return v;
}

struct WorkerState {
    System system;
    Snapshot sys;
    double sysAt = -1e9;
    bool shown = false;
};

void Step(WorkerState& w) {
    const hud::Settings s = hud::Shown();
    if (!s.enabled) {
        if (w.shown) hud::ClearPicture();
        w.shown = false;
        return;
    }
    const double now = NowMs();
    if (now - w.sysAt >= kSystemEveryMs) {
        Snapshot fresh;
        w.system.Read(fresh);
        w.sys = std::move(fresh);
        w.sysAt = now;
    }
    uint32_t width = 0, height = 0;
    std::vector<uint32_t> picture = hud::Render(Compose(w.sys), s, width, height);
    if (picture.empty()) return;
    hud::Publish(std::move(picture), width, height);
    w.shown = true;
}

bool SafeStep(WorkerState* w, unsigned long* code) {
    __try {
        Step(*w);
        return true;
    } __except (*code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void Worker() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    {
        WorkerState w;
        for (;;) {
            {
                std::unique_lock lock(g_wm);
                g_cv.wait_for(lock, std::chrono::milliseconds(kDrawEveryMs), [] { return g_stop; });
                if (g_stop) break;
            }
            unsigned long code = 0;
            try {
                if (!SafeStep(&w, &code)) {
                    Log("ERROR: exception 0x%08lX in the performance overlay's worker; the overlay is off for the "
                        "session", code);
                    break;
                }
            } catch (const std::exception& e) {
                Log("ERROR: %s in the performance overlay's worker; the overlay is off for the session", e.what());
                break;
            }
        }
    }
    hud::ClearPicture();
    std::lock_guard lock(g_wm);
    if (!g_stop) g_faulted = true;
}

void StartWorker() {
    std::lock_guard lock(g_wm);
    if (g_worker.joinable() || g_faulted) return;
    g_stop = false;
    g_worker = std::thread(Worker);
}

}  // namespace

void OnFrame(const Sample& s, float dlssMs) {
    if (dlssMs >= 0) {
        g_dlssMs += dlssMs;
        ++g_dlssFrames;
    }
    std::lock_guard lock(g_m);
    g_ring[g_count % kRing] = s;
    ++g_count;
}

void Tick() {
    const hud::Settings s = hud::Shown();
    if (s.hotkey && s.key) {
        panelinput::Start();
        panelinput::SetOverlayHotkey(s.modifier, s.key);
    } else {
        panelinput::SetOverlayHotkey(0, 0);
    }
    if (!s.enabled) {
        g_on = false;
        return;
    }
    const double now = NowMs();
    NoteAdapter();
    if (!g_on) {
        g_on = true;
        g_base = Take(now);
        g_race = RaceTotals{};
        g_raceStreak = 0;
        {
            std::lock_guard lock(g_m);
            g_second = Snapshot{};
        }
        StartWorker();
        return;
    }
    if (now - g_base.at < 1000) return;
    const Totals cur = Take(now);
    if (!OnTrack(g_base, cur))
        g_raceStreak = 0;
    else if (++g_raceStreak > kRaceSettleSec)
        AddRace(g_race, g_base, cur);
    Snapshot v = Measure(g_base, cur, g_race);
    g_base = cur;
    std::lock_guard lock(g_m);
    g_second = std::move(v);
}

void Shutdown() {
    {
        std::lock_guard lock(g_wm);
        g_stop = true;
    }
    g_cv.notify_all();
    if (g_worker.joinable()) g_worker.join();
    g_on = false;
    std::lock_guard lock(g_m);
    g_luidOk = false;
    g_adapterGen = 0;
}

NrCost MeasureNr(const nr::Totals& prev, const nr::Totals& cur) {
    NrCost c;
    const uint64_t d11 = cur.d11Frames - prev.d11Frames, frames = cur.frames - prev.frames;
    if (!d11 || !frames) return c;
    const double k = 1.0 / (double)d11;
    const double handoff = (cur.d11Handoff - prev.d11Handoff) * k;
    c.guidesMs = (cur.d11Guides - prev.d11Guides) * k;
    c.packMs = (cur.d11Pack - prev.d11Pack) * k;
    c.unpackMs = (cur.d11Unpack - prev.d11Unpack) * k;
    const uint64_t samples = cur.gpuSamples - prev.gpuSamples, calls = cur.calls - prev.calls;
    c.modelMs = samples ? (cur.gpuMs - prev.gpuMs) / (double)samples * (double)calls / (double)frames : 0.0;
    c.queueMs = (std::max)(handoff - c.modelMs, 0.0);
    c.totalMs = c.guidesMs + c.packMs + handoff + c.unpackMs;
    c.atlasMp = cur.atlasMp;
    c.valid = true;
    return c;
}

const char* NrIdleNote() {
    return !Cfg().dlaa      ? "DLSS is off: turn it on in the settings and restart the game"
           : !nr::FinalOn() ? "DLSS5 is switched off"
           : dlaa::GetUpscalerSwitch() == 1 ? "DLSS5 runs with NVIDIA DLSS only, not with AMD FSR"
                            : "No images went through DLSS5 in the last second";
}

}  // namespace qvfr::perf
