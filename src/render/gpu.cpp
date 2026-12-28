#include "gpu.h"

#include <atomic>
#include <bitset>
#include <mutex>
#include <string>
#include <utility>

#include "common.h"

namespace qvfr::gpu {

namespace {

// ---------------------------------------------------------------- device

std::mutex g_m;
ID3D11Device* g_dev = nullptr;                       // referenced
std::atomic<ID3D11DeviceContext*> g_ctx{nullptr};   // referenced
std::atomic<uint32_t> g_gen{0};
bool g_faultLogged = false;

template <class F>
bool Seh(const char* where, F&& f) {
    unsigned long code = 0;
    __try {
        f();
        return true;
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        if (!g_faultLogged) {
            g_faultLogged = true;
            Log("ERROR: exception 0x%08lX in the GPU module (%s); the device stays as it was", code, where);
        }
        return false;
    }
}

// ---------------------------------------------------------------- timestamps

// Marks: frame begin, frame end, then begin and end of every phase, then of every span.
constexpr int kFrameBegin = 0, kFrameEnd = 1;
constexpr int kSpanBase = 2 + 2 * kPhases;
constexpr int kMarks = kSpanBase + 2 * kSpans;
using Marks = std::bitset<kMarks>;
constexpr int kSlots = 6;  // frames in flight; at 72 Hz the results are ready after 2 to 3 frames
constexpr int kReady = 32;
constexpr int kTaskMax = 256;  // engine tasks measured in a frame (four eye groups: about 130)

struct Slot {
    ID3D11Query* disjoint = nullptr;
    ID3D11Query* ts[kMarks] = {};
    Marks issued;  // the marks set in this frame
    ID3D11Query* taskTs[2 * kTaskMax] = {};  // begin and end of each task, made when gpu_tasks is first on
    int taskId[kTaskMax] = {};
    std::bitset<kTaskMax> taskEnded;
    int tasks = 0;
    ID3D11Query *stat[kStats] = {}, *passed[kStats] = {};  // made when gpu_stats is first on
    std::bitset<kStats> statBegun, statEnded;
    uint64_t frame = 0;
    enum State { Free, Open, Pending } state = Free;
};

Slot g_slot[kSlots];
int g_cur = -1;
DWORD g_thread = 0;
bool g_createFailed = false;
bool g_firstLogged = false;
uint64_t g_dropped = 0, g_disjoint = 0;
std::atomic<bool> g_tasksOn{false};
bool g_tasksFailed = false;
uint64_t g_tasksOver = 0;  // tasks past kTaskMax in their frame
std::vector<std::string> g_taskNames;
std::atomic<bool> g_statsOn{false};
bool g_statsFailed = false;
Result g_ready[kReady];
int g_readyHead = 0, g_readyCount = 0;

const char* const kPhaseNames[kPhases] = {"outer_l", "outer_r", "focus_l", "focus_r", "compose_l", "compose_r"};
const char* const kSpanNames[kSpans] = {
    "p1 outer L",   "p1 outer R",   "p1 focus L",    "p1 focus R",    "lights outer L", "lights outer R",
    "lights focus L", "lights focus R", "p3 outer L", "p3 outer R",   "p3 focus L",     "p3 focus R",
    "early L",      "early R",      "copy back L",   "copy back R",   "extract L",      "extract R",
    "mask stash L", "mask stash R", "fill L",        "fill R",         "fwd out L",      "fwd out R",
    "dlss outer L", "dlss outer R", "dlss focus L",  "dlss focus R",
    "dlss eval outer L", "dlss eval outer R", "dlss eval focus L", "dlss eval focus R",
    "dlss motion outer L", "dlss motion outer R", "dlss motion focus L", "dlss motion focus R",
    "dlss displays outer L", "dlss displays outer R", "dlss displays focus L", "dlss displays focus R",
    "carry outer L", "carry outer R", "carry focus L", "carry focus R",
    "frame gen inputs outer L", "frame gen inputs outer R", "frame gen inputs focus L", "frame gen inputs focus R",
    "o3 in L", "o3 in R", "o3 mvr L", "o3 mvr R", "o3 back L", "o3 back R", "o3 out L", "o3 out R",
    "live track outer L", "live track outer R", "live track focus L", "live track focus R", "early map L", "early map R"};

template <class T>
void SafeRelease(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

void ReleaseQueriesLocked() {
    for (Slot& s : g_slot) {
        SafeRelease(s.disjoint);
        for (auto*& q : s.ts) SafeRelease(q);
        for (auto*& q : s.taskTs) SafeRelease(q);
        for (auto*& q : s.stat) SafeRelease(q);
        for (auto*& q : s.passed) SafeRelease(q);
        s = Slot{};
    }
    g_cur = -1;
    g_readyHead = g_readyCount = 0;
    g_createFailed = false;
    g_tasksFailed = false;
    g_statsFailed = false;
}

bool CreateTaskQueriesLocked(Slot& s) {
    if (s.taskTs[2 * kTaskMax - 1]) return true;
    if (g_tasksFailed || !g_dev) return false;
    const D3D11_QUERY_DESC ts{D3D11_QUERY_TIMESTAMP, 0};
    for (auto*& q : s.taskTs) {
        if (q) continue;
        const HRESULT hr = g_dev->CreateQuery(&ts, &q);
        if (SUCCEEDED(hr)) continue;
        q = nullptr;
        g_tasksFailed = true;
        Log("GPU timing: cannot create the queries of the engine's tasks (0x%08lX); no GPU times per task",
            (unsigned long)hr);
        return false;
    }
    return true;
}

int StatOf(Span s) {
    for (int i = 0; i < kStats; ++i)
        if (kStatSpans[i] == s) return i;
    return -1;
}
bool CreateStatQueriesLocked(Slot& s) {
    if (s.passed[kStats - 1]) return true;
    if (g_statsFailed || !g_dev) return false;
    const D3D11_QUERY_DESC sd{D3D11_QUERY_PIPELINE_STATISTICS, 0}, od{D3D11_QUERY_OCCLUSION, 0};
    for (int i = 0; i < kStats; ++i) {
        HRESULT hr = s.stat[i] ? S_OK : g_dev->CreateQuery(&sd, &s.stat[i]);
        if (SUCCEEDED(hr) && !s.passed[i]) hr = g_dev->CreateQuery(&od, &s.passed[i]);
        if (SUCCEEDED(hr)) continue;
        g_statsFailed = true;
        Log("GPU timing: cannot create the pipeline statistics queries (0x%08lX)", (unsigned long)hr);
        return false;
    }
    return true;
}
void StatBeginLocked(Span span) {
    const int i = StatOf(span);
    if (i < 0 || g_cur < 0 || GetCurrentThreadId() != g_thread) return;
    Slot& s = g_slot[g_cur];
    ID3D11DeviceContext* ctx = g_ctx.load();
    if (s.state != Slot::Open || s.statBegun[i] || !ctx || !CreateStatQueriesLocked(s)) return;
    ctx->Begin(s.stat[i]);
    ctx->Begin(s.passed[i]);
    s.statBegun.set(i);
}
void StatEndLocked(ID3D11DeviceContext* ctx, Slot& s, int i) {
    if (i < 0 || !ctx || !s.statBegun[i] || s.statEnded[i]) return;
    ctx->End(s.passed[i]);
    ctx->End(s.stat[i]);
    s.statEnded.set(i);
}

bool CreateQueriesLocked() {
    if (g_slot[0].disjoint) return true;
    if (g_createFailed || !g_dev) return false;
    D3D11_QUERY_DESC dj{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, ts{D3D11_QUERY_TIMESTAMP, 0};
    HRESULT hr = S_OK;
    for (Slot& s : g_slot) {
        if (SUCCEEDED(hr)) hr = g_dev->CreateQuery(&dj, &s.disjoint);
        for (auto*& q : s.ts)
            if (SUCCEEDED(hr)) hr = g_dev->CreateQuery(&ts, &q);
    }
    if (FAILED(hr)) {
        ReleaseQueriesLocked();
        g_createFailed = true;
        Log("GPU timing: cannot create the timestamp queries (0x%08lX); no GPU times", (unsigned long)hr);
        return false;
    }
    Log("GPU timing: %d frames x (1 disjoint + %d timestamp) queries", kSlots, kMarks);
    return true;
}

float Ms(const uint64_t* t, const Marks& issued, int a, int b, double freq) {
    if (!issued[a] || !issued[b] || t[b] < t[a]) return -1;
    return (float)((t[b] - t[a]) * 1000.0 / freq);
}

// True when the slot is done with (read or discarded), false while the GPU has not finished it.
bool ReadLocked(ID3D11DeviceContext* ctx, Slot& s) {
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    if (ctx->GetData(s.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return false;
    uint64_t t[kMarks] = {};
    for (int m = 0; m < kMarks; ++m) {
        if (!s.issued[m]) continue;
        if (ctx->GetData(s.ts[m], &t[m], sizeof(t[m]), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return false;
    }
    uint64_t tt[2 * kTaskMax] = {};
    for (int k = 0; k < 2 * s.tasks; ++k) {
        if ((k & 1) && !s.taskEnded[k / 2]) continue;
        if (ctx->GetData(s.taskTs[k], &tt[k], sizeof(tt[k]), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return false;
    }
    PassStats stats[kStats];
    for (int i = 0; i < kStats; ++i) {
        if (!s.statEnded[i]) continue;
        D3D11_QUERY_DATA_PIPELINE_STATISTICS d{};
        UINT64 passed = 0;
        if (ctx->GetData(s.stat[i], &d, sizeof(d), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            ctx->GetData(s.passed[i], &passed, sizeof(passed), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            return false;
        stats[i] = {true, d.VSInvocations, d.CInvocations, d.CPrimitives, d.PSInvocations, passed};
    }
    s.state = Slot::Free;
    if (dj.Disjoint || !dj.Frequency) {
        ++g_disjoint;
        return true;
    }
    Result r;
    r.frame = s.frame;
    r.frameMs = Ms(t, s.issued, kFrameBegin, kFrameEnd, (double)dj.Frequency);
    for (int p = 0; p < kPhases; ++p) r.phaseMs[p] = Ms(t, s.issued, 2 + 2 * p, 3 + 2 * p, (double)dj.Frequency);
    for (int p = 0; p < kSpans; ++p)
        r.spanMs[p] = Ms(t, s.issued, kSpanBase + 2 * p, kSpanBase + 1 + 2 * p, (double)dj.Frequency);
    for (int i = 0; i < kStats; ++i) r.stats[i] = stats[i];
    r.tasks.reserve(s.tasks);
    for (int k = 0; k < s.tasks; ++k) {
        const uint64_t a = tt[2 * k], b = tt[2 * k + 1], start = t[kFrameBegin];
        if (!s.taskEnded[k] || b < a || a < start) continue;
        const double toMs = 1000.0 / (double)dj.Frequency;
        r.tasks.push_back({s.taskId[k], (float)((a - start) * toMs), (float)((b - a) * toMs)});
    }
    if (!g_firstLogged) {
        g_firstLogged = true;
        Log("GPU timing: first frame %llu read (timestamp frequency %llu Hz), frame %.3f ms",
            (unsigned long long)r.frame, (unsigned long long)dj.Frequency, r.frameMs);
    }
    if (g_readyCount == kReady) {  // nobody takes them: keep the newest
        g_readyHead = (g_readyHead + 1) % kReady;
        --g_readyCount;
    }
    g_ready[(g_readyHead + g_readyCount) % kReady] = std::move(r);
    ++g_readyCount;
    return true;
}

void MarkLocked(int m) {
    if (g_cur < 0 || GetCurrentThreadId() != g_thread) return;
    Slot& s = g_slot[g_cur];
    if (s.state != Slot::Open || s.issued[m]) return;
    ID3D11DeviceContext* ctx = g_ctx.load();
    if (!ctx) return;
    ctx->End(s.ts[m]);
    s.issued.set(m);
}

}  // namespace

ID3D11DeviceContext* Context() { return g_ctx.load(std::memory_order_acquire); }
uint32_t Generation() { return g_gen.load(); }

namespace {

// `dev` (one reference, taken over) as the game's device. True when it replaced another one.
bool UseDevice(ID3D11Device* dev) {
    bool changed = false;
    {
        std::lock_guard lock(g_m);
        if (dev == g_dev) {
            dev->Release();
            return false;
        }
        ID3D11DeviceContext* ctx = nullptr;
        dev->GetImmediateContext(&ctx);
        if (!ctx) {
            dev->Release();
            return false;
        }
        ReleaseQueriesLocked();
        ID3D11DeviceContext* old = g_ctx.exchange(ctx);
        if (old) old->Release();
        bool had = g_dev != nullptr;
        if (g_dev) g_dev->Release();
        g_dev = dev;  // the reference from GetDevice
        uint32_t gen = ++g_gen;
        changed = had;
        Log("GPU: %s D3D11 device %p, immediate context %p (generation %u)", had ? "NEW" : "game", (void*)dev,
            (void*)ctx, gen);
    }
    return changed;
}

}  // namespace

bool OnSubmitTexture(void* d3dTexture) {
    if (!d3dTexture) return false;
    bool changed = false;
    Seh("device check", [&] {
        ID3D11Texture2D* t = nullptr;
        if (FAILED(static_cast<IUnknown*>(d3dTexture)->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t)) || !t)
            return;
        ID3D11Device* dev = nullptr;
        t->GetDevice(&dev);
        t->Release();
        if (dev) changed = UseDevice(dev);
    });
    return changed;
}

bool OnDevice(void* d3d11Device) {
    if (!d3d11Device) return false;
    bool changed = false;
    Seh("device", [&] {
        ID3D11Device* dev = nullptr;
        if (FAILED(static_cast<IUnknown*>(d3d11Device)->QueryInterface(__uuidof(ID3D11Device), (void**)&dev)) || !dev)
            return;
        changed = UseDevice(dev);
    });
    return changed;
}

const char* PhaseName(int p) { return p >= 0 && p < kPhases ? kPhaseNames[p] : "?"; }
const char* SpanName(int s) { return s >= 0 && s < kSpans ? kSpanNames[s] : "?"; }

bool Enabled() { return Cfg().GpuTimes() && g_ctx.load() != nullptr; }

void FrameStart(uint64_t no) {
    if (!Cfg().GpuTimes()) return;
    Guarded("gpu::FrameStart", [&] {
        std::lock_guard lock(g_m);
        ID3D11DeviceContext* ctx = g_ctx.load();
        if (!ctx || !CreateQueriesLocked()) return;
        g_thread = GetCurrentThreadId();
        if (g_cur >= 0 && g_slot[g_cur].state == Slot::Open) {
            for (int i = 0; i < kStats; ++i) StatEndLocked(ctx, g_slot[g_cur], i);
            ctx->End(g_slot[g_cur].disjoint);
            g_slot[g_cur].state = Slot::Pending;
        }
        // Oldest first; the GPU finishes frames in order, so the first one not ready ends the scan.
        for (int k = 1; k <= kSlots; ++k) {
            Slot& s = g_slot[(g_cur + k + kSlots) % kSlots];
            if (s.state == Slot::Pending && !ReadLocked(ctx, s)) break;
        }
        int next = (g_cur + 1 + kSlots) % kSlots;
        Slot& s = g_slot[next];
        if (s.state == Slot::Pending) {
            ++g_dropped;
            if (g_dropped == 1 || g_dropped % 1000 == 0)
                Log("GPU timing: frame %llu still not finished after %d frames, dropped (%llu so far)",
                    (unsigned long long)s.frame, kSlots, (unsigned long long)g_dropped);
        }
        s.state = Slot::Open;
        s.issued.reset();
        s.taskEnded.reset();
        s.tasks = 0;
        s.statBegun.reset();
        s.statEnded.reset();
        s.frame = no;
        g_cur = next;
        ctx->Begin(s.disjoint);
        MarkLocked(kFrameBegin);
    });
}

void FrameEnd() {
    if (!Cfg().GpuTimes()) return;
    Guarded("gpu::FrameEnd", [&] {
        std::lock_guard lock(g_m);
        MarkLocked(kFrameEnd);
    });
}

void Begin(Phase p) {
    if (!Cfg().GpuTimes()) return;
    Guarded("gpu::Begin", [&] {
        std::lock_guard lock(g_m);
        MarkLocked(2 + 2 * p);
    });
}

void End(Phase p) {
    if (!Cfg().GpuTimes()) return;
    Guarded("gpu::End", [&] {
        std::lock_guard lock(g_m);
        MarkLocked(3 + 2 * p);
    });
}

void SpanBegin(Span s) {
    if (!Cfg().GpuTimes() || s < 0 || s >= kSpans) return;
    Guarded("gpu::SpanBegin", [&] {
        std::lock_guard lock(g_m);
        MarkLocked(kSpanBase + 2 * s);
        if (StatsOn()) StatBeginLocked(s);
    });
}

void SpanEnd(Span s) {
    if (!Cfg().GpuTimes() || s < 0 || s >= kSpans) return;
    Guarded("gpu::SpanEnd", [&] {
        std::lock_guard lock(g_m);
        if (g_cur >= 0 && GetCurrentThreadId() == g_thread && g_slot[g_cur].state == Slot::Open)
            StatEndLocked(g_ctx.load(), g_slot[g_cur], StatOf(s));
        MarkLocked(kSpanBase + 1 + 2 * s);
    });
}

void SetStats(bool on) {
    if (g_statsOn.exchange(on) != on) Log("GPU timing: pipeline statistics of outer's passes %s", on ? "on" : "off");
}
bool StatsOn() { return g_statsOn.load(std::memory_order_relaxed); }

void SetTasks(bool on) {
    if (g_tasksOn.exchange(on) != on) Log("GPU timing: a time for every engine task %s", on ? "on" : "off");
}

bool TasksOn() { return g_tasksOn.load(std::memory_order_relaxed); }

int TaskId(const char* name) {
    std::lock_guard lock(g_m);
    for (size_t i = 0; i < g_taskNames.size(); ++i)
        if (g_taskNames[i] == name) return (int)i;
    if (g_taskNames.size() >= 1024) return -1;
    g_taskNames.push_back(name);
    return (int)g_taskNames.size() - 1;
}

const char* TaskName(int id) {
    static thread_local std::string name;  // the table may grow while the caller reads
    std::lock_guard lock(g_m);
    name = id >= 0 && id < (int)g_taskNames.size() ? g_taskNames[id] : "?";
    return name.c_str();
}

int TaskBegin(int id) {
    if (id < 0 || !TasksOn() || !Cfg().GpuTimes()) return -1;
    int entry = -1;
    Guarded("gpu::TaskBegin", [&] {
        std::lock_guard lock(g_m);
        if (g_cur < 0 || GetCurrentThreadId() != g_thread) return;
        Slot& s = g_slot[g_cur];
        ID3D11DeviceContext* ctx = g_ctx.load();
        if (s.state != Slot::Open || !ctx || !CreateTaskQueriesLocked(s)) return;
        if (s.tasks == kTaskMax) {
            if (!g_tasksOver++) Log("GPU timing: more than %d engine tasks in frame %llu, the rest is not measured",
                                    kTaskMax, (unsigned long long)s.frame);
            return;
        }
        entry = s.tasks++;
        s.taskId[entry] = id;
        ctx->End(s.taskTs[2 * entry]);
    });
    return entry;
}

void TaskEnd(int entry) {
    if (entry < 0) return;
    Guarded("gpu::TaskEnd", [&] {
        std::lock_guard lock(g_m);
        if (g_cur < 0 || GetCurrentThreadId() != g_thread) return;
        Slot& s = g_slot[g_cur];
        ID3D11DeviceContext* ctx = g_ctx.load();
        // A task that was open over FrameStart: the slot is another frame's by now.
        if (s.state != Slot::Open || !ctx || entry >= s.tasks || s.taskEnded[entry]) return;
        ctx->End(s.taskTs[2 * entry + 1]);
        s.taskEnded.set(entry);
    });
}

int Take(Result* out, int max) {
    int n = 0;
    Guarded("gpu::Take", [&] {
        std::lock_guard lock(g_m);
        while (n < max && g_readyCount > 0) {
            out[n++] = std::move(g_ready[g_readyHead]);
            g_readyHead = (g_readyHead + 1) % kReady;
            --g_readyCount;
        }
    });
    return n;
}

void Release() {
    Seh("Release", [&] {
        std::lock_guard lock(g_m);
        if (g_dropped || g_disjoint)
            Log("GPU timing: %llu frames dropped (not finished in time), %llu disjoint", (unsigned long long)g_dropped,
                (unsigned long long)g_disjoint);
        ReleaseQueriesLocked();
        ID3D11DeviceContext* old = g_ctx.exchange(nullptr);
        if (old) old->Release();
        SafeRelease(g_dev);
        ++g_gen;  // a later session starts from a new generation, so cached objects are dropped
        g_dropped = g_disjoint = 0;
        g_firstLogged = false;
    });
}

}  // namespace qvfr::gpu
