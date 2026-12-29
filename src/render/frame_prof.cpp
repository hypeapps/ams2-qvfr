#include "frame_prof.h"

#include "common.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace qvfr::frameprof {

std::atomic<bool> g_live{false};

namespace {

enum Phase : uint8_t { PWgp, PPre, PGroup, PBetween, PPost, PSubmitL, PMid, PSubmitR, PAfter, kPhases };
const char* const kPhaseNames[kPhases] = {"WaitGetPoses (proxy and runtime)", "before the eye groups", "in the eye groups",
                                          "between the eye groups", "after the eye groups", "Submit L",
                                          "between Submit L and R", "Submit R", "after Submit R"};
const char* const kPartNames[(int)Part::kCount] = {"proxy WGP before the runtime", "proxy WGP after the runtime",
                                                   "proxy Submit before the composition", "proxy composition",
                                                   "proxy GPU frame end", "proxy overlays", "proxy Submit after the runtime"};
const char* const kGroupNames[4] = {"outer L", "outer R", "focus L", "focus R"};

enum Kind : uint8_t { KNone, KTask, KVr, KPart, KOther };
constexpr int kMaxBuckets = 256;
constexpr int kHash = 1024;  // power of two, > kMaxBuckets
constexpr int kMaxDepth = 64;
constexpr int kVrIface = 1, kVrSubmit = 4;  // IVRCompositor::Submit in the generated wrappers

struct Bucket {
    Kind kind = KNone;
    uint64_t key = 0;
    char name[64] = "";
};
struct Slot {
    uint64_t key = 0;
    int idx = -1;
};

std::atomic<bool> g_want{false};
DWORD g_tid = 0;
TaskNamer g_taskNamer = nullptr;
VrNamer g_vrNamer = nullptr;

// Render thread only from here on.
Bucket g_buckets[kMaxBuckets];
int g_nBuckets = 0;
Slot g_hash[kHash];
uint64_t g_ticks[kPhases][kMaxBuckets];
uint32_t g_calls[kPhases][kMaxBuckets];
uint64_t g_groupTicks[4];
uint64_t g_frames = 0, g_totalFrames = 0;
uint64_t g_gameTicks = 0, g_gameFrames = 0;  // the runtime's WaitGetPoses return to its Submit R return
int64_t g_gameStart = 0, g_gameEnd = 0;
int g_stack[kMaxDepth];
int g_depth = 0;
uint32_t g_epoch = 1;
Phase g_phase = PAfter;
int g_group = -1;
int64_t g_last = 0;
int64_t g_freq = 0;
int g_wgpFrom = 0, g_submitFrom[2] = {};  // the bucket on top when they were called
uint64_t g_mismatch = 0, g_overflow = 0;
bool g_logged = false;

int64_t Now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

bool OnRenderThread() { return GetCurrentThreadId() == g_tid; }

void ResetCounters() {
    memset(g_ticks, 0, sizeof(g_ticks));
    memset(g_calls, 0, sizeof(g_calls));
    memset(g_groupTicks, 0, sizeof(g_groupTicks));
    g_frames = g_gameTicks = g_gameFrames = 0;
    g_mismatch = g_overflow = 0;
}

void InitBuckets() {
    for (Slot& s : g_hash) s = Slot{};
    g_nBuckets = 1;
    g_buckets[0] = Bucket{};
    snprintf(g_buckets[0].name, sizeof(g_buckets[0].name), "no task");
}

// The interval since the previous mark goes to the running eye group or to the innermost scope of the phase.
void Advance(int64_t now) {
    const uint64_t d = (uint64_t)(now - g_last);
    g_last = now;
    if (g_group >= 0)
        g_groupTicks[g_group] += d;
    else
        g_ticks[g_phase][g_depth ? g_stack[g_depth - 1] : 0] += d;
}

int Find(Kind kind, uint64_t id, void* task) {
    const uint64_t key = (uint64_t)kind << 60 ^ id;
    uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 54) & (kHash - 1);
    for (int i = 0; i < kHash; ++i, h = (h + 1) & (kHash - 1)) {
        Slot& s = g_hash[h];
        if (s.idx >= 0 && s.key == key) return s.idx;
        if (s.idx >= 0) continue;
        if (g_nBuckets >= kMaxBuckets - 1) {  // the last bucket collects the rest
            ++g_overflow;
            Bucket& o = g_buckets[kMaxBuckets - 1];
            if (o.kind != KOther) {
                o.kind = KOther;
                snprintf(o.name, sizeof(o.name), "other (past %d kinds)", kMaxBuckets - 1);
            }
            return kMaxBuckets - 1;
        }
        const int idx = g_nBuckets++;
        Bucket& b = g_buckets[idx];
        b.kind = kind;
        b.key = key;
        b.name[0] = 0;
        if (kind == KTask) {
            if (!g_taskNamer || !g_taskNamer(task, b.name, sizeof(b.name)))
                snprintf(b.name, sizeof(b.name), "task@%llX", (unsigned long long)id);
        } else if (kind == KVr) {
            const char* n = g_vrNamer ? g_vrNamer((int)(id >> 8), (int)(id & 0xff)) : nullptr;
            snprintf(b.name, sizeof(b.name), "OpenVR %s", n ? n : "?");
        } else if (kind == KPart) {
            snprintf(b.name, sizeof(b.name), "%s", kPartNames[id]);
        }
        s.key = key;
        s.idx = idx;
        return idx;
    }
    return kMaxBuckets - 1;
}

// Pushes a bucket; returns the depth after the push (0: nothing pushed).
int PushBucket(Kind kind, uint64_t id, void* task) {
    if (!OnRenderThread() || g_depth >= kMaxDepth) return 0;
    const int idx = Find(kind, id, task);
    if (g_group < 0) {  // in an eye group every interval is the group's: no clock needed
        Advance(Now());
        ++g_calls[g_phase][idx];
    }
    g_stack[g_depth++] = idx;
    return g_depth;
}

void SetPhase(Phase p) {
    Advance(Now());
    g_phase = p;
}

const char* NameOf(int idx) { return g_buckets[idx].name; }

std::string PhaseLine(Phase p, double perTick, uint64_t frames, double* total) {
    std::vector<int> idx;
    double sum = 0;
    for (int i = 0; i < kMaxBuckets; ++i)
        if (g_ticks[p][i]) {
            idx.push_back(i);
            sum += g_ticks[p][i] * perTick;
        }
    std::sort(idx.begin(), idx.end(), [&](int a, int b) { return g_ticks[p][a] > g_ticks[p][b]; });
    std::string line;
    int shown = 0;
    for (int i : idx) {
        const double ms = g_ticks[p][i] * perTick;
        if (ms < 0.001 || shown >= 40) break;
        char item[128];
        const double calls = (double)g_calls[p][i] / frames;
        if (i && calls > 0 && (calls < 0.995 || calls > 1.005))
            snprintf(item, sizeof(item), "%s %.3f x%.2f", NameOf(i), ms, calls);
        else
            snprintf(item, sizeof(item), "%s %.3f", NameOf(i), ms);
        line += (line.empty() ? "" : ", ") + std::string(item);
        ++shown;
    }
    *total = sum;
    return line;
}

}  // namespace

void SetOn(bool on) {
    if (on != g_want.exchange(on)) Log("Frame profile: %s (from the next WaitGetPoses)", on ? "on" : "off");
}

bool GetOn() { return g_want.load(); }

void SetTaskNamer(TaskNamer namer) { g_taskNamer = namer; }
void SetVrNamer(VrNamer namer) { g_vrNamer = namer; }

void WgpEnter() {
    const bool want = g_want.load(std::memory_order_relaxed);
    if (!want && !Live()) return;
    if (Live() && GetCurrentThreadId() != g_tid) return;
    if (!want) {
        g_live = false;
        ++g_epoch;  // scopes still open stay out of the next start
        g_depth = 0;
        return;
    }
    if (!Live()) {
        if (!g_freq) {
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            g_freq = f.QuadPart;
        }
        g_tid = GetCurrentThreadId();
        ++g_epoch;
        g_depth = 0;
        g_group = -1;
        g_phase = PWgp;
        g_gameStart = g_gameEnd = 0;
        InitBuckets();
        ResetCounters();
        g_last = Now();
        g_live = true;
        if (!g_logged) {
            g_logged = true;
            Log("Frame profile: counting on thread %lu (QPC %lld Hz)", g_tid, (long long)g_freq);
        }
        return;
    }
    g_wgpFrom = g_depth ? g_stack[g_depth - 1] : 0;
    SetPhase(PWgp);
}

void WgpReturned() {
    if (!Live() || !OnRenderThread()) return;
    SetPhase(PPre);
    g_gameStart = g_last;
    g_gameEnd = 0;
}

void GroupBegin(int group) {
    if (!Live() || !OnRenderThread() || group < 0 || group > 3) return;
    Advance(Now());
    g_group = group;
}

void GroupEnd(int group) {
    if (!Live() || !OnRenderThread() || group != g_group) return;
    Advance(Now());
    g_group = -1;
    g_phase = group == 3 ? PPost : PBetween;
}

void SubmitEnter(int eye) {
    if (!Live() || !OnRenderThread()) return;
    g_submitFrom[eye ? 1 : 0] = g_depth ? g_stack[g_depth - 1] : 0;
    SetPhase(eye ? PSubmitR : PSubmitL);
}

void SubmitLeave(int eye) {
    if (!Live() || !OnRenderThread()) return;
    SetPhase(eye ? PAfter : PMid);
    if (!eye) return;
    ++g_frames;
    ++g_totalFrames;
    if (g_gameStart && g_gameEnd > g_gameStart) {
        g_gameTicks += (uint64_t)(g_gameEnd - g_gameStart);
        ++g_gameFrames;
    }
    g_gameStart = g_gameEnd = 0;
}

void Scope::Pop(int depth, uint32_t epoch) {
    if (epoch != g_epoch || !OnRenderThread()) return;
    if (g_depth != depth) ++g_mismatch;
    if (g_group < 0) {
        const int64_t now = Now();
        Advance(now);
        // The runtime's Submit R returned: the game's CPU (WGP->Submit) ends.
        const Bucket& b = g_buckets[g_stack[depth - 1]];
        if (g_phase == PSubmitR && b.kind == KVr && b.key == ((uint64_t)KVr << 60 ^ (kVrIface << 8 | kVrSubmit)))
            g_gameEnd = now;
    }
    g_depth = depth - 1;
}

void TaskScope::Push(void* task) {
    uintptr_t vt = task ? *(uintptr_t*)task : 0;
    if ((depth_ = PushBucket(KTask, vt, task))) epoch_ = g_epoch;
}

void VrScope::Push(int iface, int method) {
    if ((depth_ = PushBucket(KVr, (uint64_t)(iface << 8 | method), nullptr))) epoch_ = g_epoch;
}

void PartScope::Push(Part part) {
    if ((depth_ = PushBucket(KPart, (uint64_t)part, nullptr))) epoch_ = g_epoch;
}

void LogStats() {
    if (!Live() || !OnRenderThread() || !g_frames || !g_freq) {
        if (Live() && OnRenderThread()) ResetCounters();
        return;
    }
    Advance(Now());
    const uint64_t frames = g_frames;
    const double perTick = 1000.0 / (double)g_freq / (double)frames;
    double phase[kPhases] = {};
    std::string lines[kPhases];
    for (int p = 0; p < kPhases; ++p)
        if (p != PGroup) lines[p] = PhaseLine((Phase)p, perTick, frames, &phase[p]);
    double groups[4], groupSum = 0;
    for (int g = 0; g < 4; ++g) groupSum += groups[g] = g_groupTicks[g] * perTick;
    const double game = g_gameFrames ? g_gameTicks * 1000.0 / (double)g_freq / (double)g_gameFrames : 0;
    const double outside = phase[PPre] + phase[PBetween] + phase[PPost] + phase[PSubmitL] + phase[PMid] + phase[PSubmitR];
    // The proxy's own parts and the runtime's calls in the game's CPU (every phase but WGP and after Submit R).
    double part[(int)Part::kCount] = {}, vrGame = 0;
    std::string vr;
    for (int i = 0; i < g_nBuckets; ++i) {
        const Bucket& b = g_buckets[i];
        double ms = 0, calls = 0;
        for (int p = PPre; p <= PSubmitR; ++p) {
            if (p == PGroup) continue;
            ms += g_ticks[p][i] * perTick;
            calls += g_calls[p][i];
        }
        if (b.kind == KPart) part[b.key & 0xff] = ms;
        if (b.kind == KVr && ms >= 0.0005) {
            vrGame += ms;
            char item[128];
            snprintf(item, sizeof(item), "%s %.3f x%.2f", b.name + 7, ms, calls / frames);
            vr += (vr.empty() ? "" : ", ") + std::string(item);
        }
    }
    double proxy = 0;
    for (int k = 0; k < (int)Part::kCount; ++k) proxy += part[k];
    Log("Frame profile (render thread, %llu frames, ms per frame): game CPU WGP->Submit %.3f = eye groups %.3f (outer L "
        "%.3f, outer R %.3f, focus L %.3f, focus R %.3f) + outside them %.3f (before %.3f, between %.3f, after %.3f, "
        "Submit L %.3f, between the Submits %.3f, Submit R %.3f); proxy parts outside the groups %.3f (WGP after the "
        "runtime %.3f, Submit before the composition %.3f, composition %.3f, GPU frame end %.3f, overlays %.3f, Submit "
        "after the runtime %.3f); OpenVR runtime calls in the game's CPU %.3f (%s); not in the game's CPU: WaitGetPoses "
        "%.3f, after Submit R %.3f; called from: WaitGetPoses %s, Submit L %s, Submit R %s; scope mismatches %llu",
        (unsigned long long)frames, game, groupSum, groups[0], groups[1], groups[2], groups[3], outside, phase[PPre],
        phase[PBetween], phase[PPost], phase[PSubmitL], phase[PMid], phase[PSubmitR], proxy, part[(int)Part::WgpAfter],
        part[(int)Part::SubmitPre], part[(int)Part::SubmitCompose], part[(int)Part::SubmitGpuEnd],
        part[(int)Part::SubmitOverlays], part[(int)Part::SubmitPost], vrGame, vr.c_str(), phase[PWgp], phase[PAfter],
        NameOf(g_wgpFrom), NameOf(g_submitFrom[0]), NameOf(g_submitFrom[1]), (unsigned long long)g_mismatch);
    const Phase order[] = {PPre, PBetween, PPost, PSubmitL, PMid, PSubmitR, PAfter, PWgp};
    for (Phase p : order)
        if (!lines[p].empty()) Log("Frame profile, %s (%.3f ms): %s", kPhaseNames[p], phase[p], lines[p].c_str());
    if (g_overflow) Log("Frame profile: %llu scopes past %d kinds", (unsigned long long)g_overflow, kMaxBuckets - 1);
    ResetCounters();
}

uint64_t TestFrames() { return g_totalFrames; }
int TestDepth() { return g_depth; }

}  // namespace qvfr::frameprof
