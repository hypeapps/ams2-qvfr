#include "eye_consts.h"

#include <d3d11_1.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "clones.h"
#include "common.h"
#include "constant_reads.h"
#include "draw_probe.h"
#include "gpu.h"
#include "mvr_eyes.h"
#include "mvr_vs.h"
#include "sr_probe.h"

namespace qvfr::eyeconsts {

namespace {

constexpr UINT kSlots[] = {0, 1, 2, 9, 10, 11, 12, 13};
constexpr int kSlotCount = (int)std::size(kSlots), kCamera = 6, kObject = 7;  // indices of slots 12 and 13
constexpr const char* kTasks[] = {"CPhase1Render", "CPhase3Render", "CForwardRender"};
constexpr int kTaskCount = (int)std::size(kTasks);
constexpr UINT kMaxCopy = 64u << 20;   // bytes of one task's copy
constexpr UINT kMergeGap = 4096;       // windows this close to each other are copied together
constexpr int kMaxWait = 120;          // frames for the GPU to finish the copies
constexpr double kPixelNote = 0.05;    // a vertex moved further than this: the draw is listed

struct Field {
    UINT at, size;
    const char* name;
    bool camera;  // made from the eye's camera
};
// The engine's constant buffers as the shaders declare them.
constexpr Field kCommon2[] = {{0, 64, "view", true},
                              {64, 64, "viewI", true},
                              {128, 64, "projMatrix", true},
                              {192, 64, "viewProj", true},
                              {256, 64, "viewProjI", true},
                              {320, 64, "globalMatrix0", false},
                              {384, 16, "screenSpaceDimensions", false},
                              {400, 16, "frustumDimensions", false},
                              {416, 16, "depthTranslation", false},
                              {432, 16, "cLightingTransitionValues", false},
                              {448, 16, "treeAmbientBoost", false},
                              {464, 16, "viewportPixelDimensions", false},
                              {480, 16, "globalVector4", false},
                              {496, 16, "globalVector6", false},
                              {512, 16, "globalVector7", false},
                              {528, 16, "globalVector8", false},
                              {544, 16, "fog_colour_towards", false},
                              {560, 16, "fog_colour_away", false},
                              {576, 16, "fogLightDir", false},
                              {592, 16, "keyLightDir", false},
                              {608, 16, "fog_min_inv_fog1_fog2", false},
                              {624, 16, "keyLightColour", false},
                              {640, 16, "msaaMode", false},
                              {656, 16, "heightFogVector0", false},
                              {672, 16, "heightFogVector1", false},
                              {688, 16, "bonnetReflectionAndClamp", false},
                              {704, 16, "miscPhase2Flags", false},
                              {720, 16, "keyLightDirVS", false},
                              {736, 16, "worldCameraPos", true},
                              {752, 64, "prevView", true},
                              {816, 64, "prevProjMatrix", true},
                              {880, 64, "prevViewProj", true},
                              {944, 16, "cameraJitter", false},
                              {960, 16, "emissiveTextureControl", false}};
constexpr Field kCommon1[] = {{0, 64, "worldViewProj", true},     {64, 16, "encryptionKey", false},
                              {80, 64, "world", false},           {144, 64, "worldView", true},
                              {208, 64, "worldI", false},         {272, 64, "prevWorld", false},
                              {336, 64, "prevWorldView", true},   {400, 64, "prevWorldViewProj", true}};
constexpr UINT kCommon2Bytes = 976, kCommon1Bytes = 464;
// kPixels: viewportPixelDimensions; screenSpaceDimensions.xy is the scale of the screen UV.
constexpr UINT kView = 0, kProj = 128, kPixels = 464, kWvp = 0, kWorld = 80, kWorldView = 144;

struct Window {
    int buffer = -1;  // of the task's buffers, -1: nothing bound
    UINT at = 0, bytes = 0;
};
struct Draw {
    ID3D11VertexShader* vs = nullptr;  // only compared and named, not referenced
    ID3D11PixelShader* ps = nullptr;
    const char* kind = "";
    UINT count = 0, start = 0;
    Window w[2][kSlotCount];  // vertex, pixel shader
};
struct Run {
    int buffer;
    UINT begin, end, to;  // [begin, end) of the buffer is at `to` in the copy
};
struct TaskData {
    std::vector<Draw> draws;
    std::vector<ID3D11Buffer*> buffers;  // referenced until the copy
    std::vector<UINT> sizes;
    std::vector<Run> runs;
    ID3D11Buffer* staging = nullptr;
    const uint8_t* data = nullptr;  // while mapped
    bool overflow = false;
};

struct Reads {
    std::vector<dxbc::ConstantRead> constants;
    char sum[40] = "?";  // the DXBC checksum
};
std::mutex g_readsM;
std::unordered_map<const void*, std::shared_ptr<const Reads>> g_reads;  // by shader

TaskData g_tasks[2][kTaskCount];
TaskData* g_now = nullptr;  // the task running
bool g_fault = false;
bool g_pending = false;  // copies wait for the GPU
int g_waited = 0;
uint64_t g_frame = 0, g_probed = 0;
double g_next = 0;  // ms, the next probe
int g_every = 0;
ID3D11DeviceContext* g_testCtx = nullptr;
Result g_result;

template <class F>
void Guard(const char* where, F&& f) {
    if (g_fault) return;
    unsigned long code = 0;
    __try {
        f();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        g_fault = true;
        g_now = nullptr;
        drawprobe::Set(drawprobe::EyeConsts, false);
        Log("ERROR: exception 0x%08lX in the eye constants probe (%s); off for this session", code, where);
    }
}

double NowMs() {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return 1000.0 * (double)t.QuadPart / (double)f.QuadPart;
}

void Clear(TaskData& t) {
    for (ID3D11Buffer* b : t.buffers) b->Release();
    if (t.staging) t.staging->Release();
    t = TaskData{};
}
void ClearAll() {
    for (auto& eye : g_tasks)
        for (TaskData& t : eye) Clear(t);
    g_pending = false;
}

void Capture(ID3D11DeviceContext* c, const char* kind, UINT count, UINT start) {
    TaskData& t = *g_now;
    ID3D11DeviceContext1* c1 = nullptr;
    c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1);
    if (!c1) return;
    Draw d;
    d.kind = kind;
    d.count = count;
    d.start = start;
    c->VSGetShader(&d.vs, nullptr, nullptr);
    c->PSGetShader(&d.ps, nullptr, nullptr);
    if (d.vs) d.vs->Release();  // compared by address: both eyes draw within the frame
    if (d.ps) d.ps->Release();
    for (int stage = 0; stage < 2; ++stage)
        for (int s = 0; s < kSlotCount; ++s) {
            ID3D11Buffer* b = nullptr;
            UINT first = 0, num = 0;
            if (stage == 0)
                c1->VSGetConstantBuffers1(kSlots[s], 1, &b, &first, &num);
            else
                c1->PSGetConstantBuffers1(kSlots[s], 1, &b, &first, &num);
            if (!b) continue;
            auto it = std::find(t.buffers.begin(), t.buffers.end(), b);
            Window& w = d.w[stage][s];
            w.buffer = (int)(it - t.buffers.begin());
            if (it == t.buffers.end()) {
                D3D11_BUFFER_DESC bd{};
                b->GetDesc(&bd);
                t.buffers.push_back(b);  // keeps the reference
                t.sizes.push_back(bd.ByteWidth);
            } else {
                b->Release();
            }
            const UINT size = t.sizes[(size_t)w.buffer];
            w.at = std::min(first * 16, size);
            w.bytes = std::min(num * 16, size - w.at);
        }
    t.draws.push_back(d);
    c1->Release();
}

// The windows of the task that ended into one staging buffer.
void CopyWindows(ID3D11DeviceContext* c, TaskData& t) {
    std::vector<Run> all;
    for (const Draw& d : t.draws)
        for (const auto& stage : d.w)
            for (const Window& w : stage)
                if (w.buffer >= 0 && w.bytes) all.push_back({w.buffer, w.at, w.at + w.bytes, 0});
    std::sort(all.begin(), all.end(), [](const Run& a, const Run& b) { return std::tie(a.buffer, a.begin) < std::tie(b.buffer, b.begin); });
    for (const Run& r : all) {
        if (!t.runs.empty() && t.runs.back().buffer == r.buffer && r.begin <= t.runs.back().end + kMergeGap)
            t.runs.back().end = std::max(t.runs.back().end, r.end);
        else
            t.runs.push_back(r);
    }
    uint64_t total = 0;
    for (Run& r : t.runs) {
        r.to = (UINT)std::min<uint64_t>(total, kMaxCopy);
        total += r.end - r.begin;
    }
    t.overflow = total > kMaxCopy;
    ID3D11Device* dev = nullptr;
    if (total && !t.overflow) c->GetDevice(&dev);
    if (dev) {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = (UINT)total;
        bd.Usage = D3D11_USAGE_STAGING;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &t.staging)) && t.staging) {
            clones::RawScope raw;  // our copies pass the clones' hooks as they are
            for (const Run& r : t.runs) {
                const D3D11_BOX box{r.begin, 0, 0, r.end, 1, 1};
                c->CopySubresourceRegion(t.staging, 0, r.to, 0, 0, t.buffers[(size_t)r.buffer], 0, &box);
            }
        }
        dev->Release();
    }
    for (ID3D11Buffer* b : t.buffers) b->Release();
    t.buffers.clear();
}

const uint8_t* Data(const TaskData& t, const Window& w) {
    if (w.buffer < 0 || !t.data) return nullptr;
    for (const Run& r : t.runs)
        if (r.buffer == w.buffer && w.at >= r.begin && w.at + w.bytes <= r.end) return t.data + r.to + (w.at - r.begin);
    return nullptr;
}

struct M4 {
    double m[4][4];
};
M4 Load(const uint8_t* p) {
    float f[16];
    memcpy(f, p, sizeof(f));
    M4 r;
    for (int i = 0; i < 16; ++i) r.m[i / 4][i % 4] = f[i];
    return r;
}
bool Zero(const M4& a) {
    for (const auto& row : a.m)
        for (double x : row)
            if (x != 0) return false;
    return true;
}
M4 Mul(const M4& a, const M4& b) {
    M4 r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) r.m[i][j] += a.m[i][k] * b.m[k][j];
    return r;
}
bool Inverse(const M4& in, M4& out) {
    double a[4][8];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 8; ++c) a[r][c] = c < 4 ? in.m[r][c] : (c - 4 == r ? 1.0 : 0.0);
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[p][c])) p = r;
        if (std::fabs(a[p][c]) < 1e-12) return false;
        if (p != c)
            for (int k = 0; k < 8; ++k) std::swap(a[p][k], a[c][k]);
        const double d = a[c][c];
        for (int k = 0; k < 8; ++k) a[c][k] /= d;
        for (int r = 0; r < 4; ++r) {
            const double f = r == c ? 0 : a[r][c];
            for (int k = 0; k < 8; ++k) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) out.m[r][c] = a[r][c + 4];
    return true;
}
double Distance(const M4& a, const M4& b, int rows0, int rows1, int cols = 4) {
    double d = 0;
    for (int i = rows0; i < rows1; ++i)
        for (int j = 0; j < cols; ++j) d = std::max(d, std::fabs(a.m[i][j] - b.m[i][j]));
    return d;
}

struct FieldCount {
    size_t pairs = 0;
    float l = 0, r = 0;  // the first difference seen
};
struct SlotCount {
    size_t pairs = 0, same = 0, sizes = 0;
    std::map<UINT, FieldCount> fields;  // by offset: the field's in slots 12 and 13, else the 16-byte constant's
};

const Field* FieldAt(int slot, UINT at) {
    if (slot == kCamera)
        for (const Field& f : kCommon2)
            if (at >= f.at && at < f.at + f.size) return &f;
    if (slot == kObject)
        for (const Field& f : kCommon1)
            if (at >= f.at && at < f.at + f.size) return &f;
    return nullptr;
}

void Compare(SlotCount& n, int slot, const uint8_t* a, UINT aBytes, const uint8_t* b, UINT bBytes) {
    ++n.pairs;
    if (aBytes != bBytes) ++n.sizes;
    UINT bytes = std::min(aBytes, bBytes);
    if (slot == kCamera) bytes = std::min(bytes, kCommon2Bytes);  // the rest of the window is not the buffer's
    if (slot == kObject) bytes = std::min(bytes, kCommon1Bytes);
    if (!memcmp(a, b, bytes)) {
        ++n.same;
        return;
    }
    UINT last = ~0u;
    for (UINT at = 0; at + 4 <= bytes; at += 4) {
        if (!memcmp(a + at, b + at, 4)) continue;
        const Field* f = FieldAt(slot, at);
        const UINT key = f ? f->at : at & ~15u;
        if (key == last) continue;
        last = key;
        FieldCount& c = n.fields[key];
        if (!c.pairs++) {
            memcpy(&c.l, a + at, 4);
            memcpy(&c.r, b + at, 4);
        }
    }
}

// How far a vertex of the right eye moves when its position is made from the left eye's matrices.
struct Moves {
    std::vector<double> view, clip;
};

double Pixels(const double want[4], const double got[4], const float screen[2]) {
    if (want[3] < 0.05 || std::fabs(want[0]) > 1.5 * want[3] || std::fabs(want[1]) > 1.5 * want[3] || got[3] <= 0) return 0;
    const double dx = (got[0] / got[3] - want[0] / want[3]) * 0.5 * screen[0];
    const double dy = (got[1] / got[3] - want[1] / want[3]) * 0.5 * screen[1];
    return std::sqrt(dx * dx + dy * dy);
}

// p * m with the shader's precision.
void MulFloat(const double p[4], const M4& m, double out[4]) {
    for (int c = 0; c < 4; ++c) {
        float s = 0;
        for (int k = 0; k < 4; ++k) s += (float)p[k] * (float)m.m[k][c];
        out[c] = s;
    }
}

double Percentile99(std::vector<double>& v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[(v.size() - 1) * 99 / 100];
}

std::shared_ptr<const Reads> ReadsOf(const void* shader) {
    std::lock_guard lock(g_readsM);
    const auto it = g_reads.find(shader);
    return it == g_reads.end() ? nullptr : it->second;
}
int SlotIndex(UINT slot) {
    for (int s = 0; s < kSlotCount; ++s)
        if (kSlots[s] == slot) return s;
    return -1;
}
const char* SumOf(const std::shared_ptr<const Reads>& r) { return r ? r->sum : "?"; }

// One draw through what its shaders read.
struct ReadDraw {
    const Draw* d = nullptr;
    size_t index = 0;
    std::shared_ptr<const Reads> reads[2];
    std::string key;  // shaders, arguments and the bytes read, without the eye's constants
    bool camera = false, wvp = false;  // reads slot 12's camera, worldViewProj
};
ReadDraw MakeReadDraw(const TaskData& t, size_t i) {
    ReadDraw r;
    r.d = &t.draws[i];
    r.index = i;
    auto add = [&](const void* p, size_t n) { r.key.append((const char*)p, n); };
    add(&r.d->vs, sizeof(void*));
    add(&r.d->ps, sizeof(void*));
    add(&r.d->count, sizeof(UINT));
    add(&r.d->start, sizeof(UINT));
    const void* shaders[2] = {r.d->vs, r.d->ps};
    for (int stage = 0; stage < 2; ++stage) {
        r.reads[stage] = shaders[stage] ? ReadsOf(shaders[stage]) : nullptr;
        if (!r.reads[stage]) continue;
        for (const auto& c : r.reads[stage]->constants) {
            const int s = SlotIndex(c.slot);
            if (s < 0) continue;
            const Field* f = FieldAt(s, c.at);
            if (f && f->camera) {
                r.camera = r.camera || s == kCamera;
                r.wvp = r.wvp || (stage == 0 && s == kObject && f->at == kWvp);
                continue;
            }
            const Window& w = r.d->w[stage][s];
            const uint8_t* p = Data(t, w);
            const UINT have = p && c.at < w.bytes ? std::min(c.bytes, w.bytes - c.at) : 0;
            add(&have, sizeof(have));
            if (have) add(p + c.at, have);
        }
    }
    return r;
}

// The draws of a task by what their shaders read.
void ReportReads(const TaskData& l, const TaskData& r) {
    std::vector<ReadDraw> a, b;
    size_t unknown = 0;
    for (size_t i = 0; i < l.draws.size(); ++i) {
        a.push_back(MakeReadDraw(l, i));
        unknown += !a.back().reads[0] || (a.back().d->ps && !a.back().reads[1]);
    }
    for (size_t i = 0; i < r.draws.size(); ++i) b.push_back(MakeReadDraw(r, i));
    if (unknown == a.size()) {
        if (!g_testCtx) Log("  what the shaders read is not known: set [debug] eye_constants before the game starts");
        return;
    }
    std::multimap<std::string, size_t> free;  // by key: draws of the right eye
    for (size_t i = 0; i < b.size(); ++i) free.emplace(b[i].key, i);
    std::vector<std::pair<const ReadDraw*, const ReadDraw*>> pairs;
    std::vector<const ReadDraw*> alone;
    size_t moved = 0;
    for (const ReadDraw& d : a) {
        auto [first, last] = free.equal_range(d.key);
        auto best = first;
        for (auto it = first; it != last; ++it)  // the nearest place in the list
            if (std::llabs((long long)it->second - (long long)d.index) < std::llabs((long long)best->second - (long long)d.index)) best = it;
        if (first == last) {
            alone.push_back(&d);
            continue;
        }
        const ReadDraw& e = b[best->second];
        moved += e.index != d.index;
        pairs.push_back({&d, &e});
        free.erase(best);
    }
    // One camera for the whole task?
    std::set<std::string> cameras;
    std::map<std::string, size_t> cameraFields;
    const uint8_t* cam[2] = {};
    for (int e = 0; e < 2; ++e) {
        const TaskData& t = e ? r : l;
        for (const ReadDraw& d : e ? b : a) {
            const uint8_t* c = Data(t, d.d->w[0][kCamera]);
            if (!c || d.d->w[0][kCamera].bytes < kCommon2Bytes || (!d.camera && !d.wvp)) continue;
            if (!cam[e]) cam[e] = c;
            if (e) continue;
            std::string all;
            for (const Field& f : kCommon2) {
                if (!f.camera || !strncmp(f.name, "prev", 4)) continue;
                const UINT size = f.at == 736 ? 12 : f.size;  // worldCameraPos has three values
                all.append((const char*)c + f.at, size);
                if (memcmp(c + f.at, cam[0] + f.at, size)) ++cameraFields[f.name];
            }
            cameras.insert(all);
        }
    }
    std::string list;
    for (const auto& [name, n] : cameraFields) list += (list.empty() ? "" : ", ") + name + " in " + std::to_string(n);
    // The right eye's vertices with the shader patch's matrices.
    dxbc::EyeMatrices m;
    std::vector<double> moves;
    std::vector<std::string> notes;
    size_t noted = 0;
    const bool made = cam[0] && cam[1] &&
                      dxbc::MakeEyeMatrices((const float*)(cam[0] + kView), (const float*)(cam[0] + kProj),
                                            (const float*)(cam[1] + kView), (const float*)(cam[1] + kProj), m);
    for (const auto& [x, y] : pairs) {
        if (!made || !x->wvp) continue;
        const uint8_t *oa = Data(l, x->d->w[0][kObject]), *ob = Data(r, y->d->w[0][kObject]);
        if (!oa || !ob || x->d->w[0][kObject].bytes < 64 || y->d->w[0][kObject].bytes < 64) continue;
        const M4 left = Load(oa + kWvp), right = Load(ob + kWvp);
        M4 got;
        for (int i = 0; i < 4; ++i)
            for (int c = 0; c < 4; ++c) {
                float v = 0;
                for (int k = 0; k < 4; ++k) v += (float)left.m[i][k] * m.clip[c][k];
                got.m[i][c] = i == 3 ? v + m.clipOffset[c] : v;
            }
        float screen[2];
        memcpy(screen, cam[1] + kPixels, sizeof(screen));
        constexpr double kPoints[7][4] = {{0, 0, 0, 1}, {1, 0, 0, 1}, {-1, 0, 0, 1}, {0, 1, 0, 1},
                                          {0, -1, 0, 1}, {0, 0, 1, 1}, {0, 0, -1, 1}};
        double worst = 0;
        for (const auto& p : kPoints) {
            double want[4], have[4];
            MulFloat(p, right, want);
            MulFloat(p, got, have);
            worst = std::max(worst, Pixels(want, have, screen));
        }
        moves.push_back(worst);
        if (worst > kPixelNote && ++noted <= 8) {
            char line[160];
            snprintf(line, sizeof(line), "    draw %zu (right eye %zu), %s(%u, %u), VS %s: %.3f px", x->index, y->index, x->d->kind,
                     x->d->count, x->d->start, SumOf(x->reads[0]), worst);
            notes.push_back(line);
        }
    }
    const double p99 = Percentile99(moves), most = moves.empty() ? 0 : moves.back();
    Log("  by what the shaders read: %zu of %zu draws the same in both eyes (%zu at another place in the list), %zu not, %zu "
        "with an unknown shader; cameras in the task %zu%s%s; the right eye's vertices with the shader patch's matrices: up to "
        "%.4f px (99%%: %.4f) in %zu draws%s", pairs.size(), a.size(), moved, alone.size(), unknown, cameras.size(),
        list.empty() ? "" : ", other than the first draw's: ", list.c_str(), most, p99, moves.size(), made ? "" : " (NO matrices)");
    for (const std::string& n : notes) LogRaw(n.c_str());
    // Draws without a pair: against the first free draw of the right eye with the same shaders and arguments.
    std::map<std::string, size_t> why;
    std::set<size_t> open;
    for (const auto& f : free) open.insert(f.second);
    for (const ReadDraw* d : alone) {
        const ReadDraw* e = nullptr;
        for (const size_t i : open)
            if (b[i].d->vs == d->d->vs && b[i].d->ps == d->d->ps && b[i].d->count == d->d->count && b[i].d->start == d->d->start) {
                e = &b[i];
                open.erase(i);
                break;
            }
        std::string line = std::string("VS ") + SumOf(d->reads[0]) + " PS " + SumOf(d->reads[1]) + ": ";
        if (!e) line += "no such draw in the right eye";
        const void* shaders[2] = {d->d->vs, d->d->ps};
        for (int stage = 0; stage < 2 && e; ++stage) {
            if (!shaders[stage] || !d->reads[stage]) continue;
            for (const auto& c : d->reads[stage]->constants) {
                const int s = SlotIndex(c.slot);
                const Field* f = s < 0 ? nullptr : FieldAt(s, c.at);
                if (s < 0 || (f && f->camera)) continue;
                const Window &wa = d->d->w[stage][s], &wb = e->d->w[stage][s];
                const uint8_t *pa = Data(l, wa), *pb = Data(r, wb);
                if (!pa || !pb || c.at + 4 > wa.bytes || c.at + 4 > wb.bytes) continue;
                const UINT n = std::min({c.bytes, wa.bytes - c.at, wb.bytes - c.at});
                if (!memcmp(pa + c.at, pb + c.at, n)) continue;
                line += std::string(stage ? "PS" : "VS") + " cb" + std::to_string(c.slot) + " " + (c.name.empty() ? "c" + std::to_string(c.at / 16) : c.name) + ", ";
            }
        }
        ++why[line];
    }
    size_t shown = 0;
    for (const auto& [line, n] : why)
        if (++shown <= 16) LogRaw(("    " + std::to_string(n) + " x " + line).c_str());
    if (why.size() > 16) Log("    and %zu more kinds", why.size() - 16);
    g_result.readPairs += pairs.size();
    g_result.readMoved += moved;
    g_result.readAlone += alone.size();
    g_result.cameras = std::max(g_result.cameras, cameras.size());
    g_result.pixelsPatch = std::max(g_result.pixelsPatch, most);
}

void ReportTask(int task, const TaskData& l, const TaskData& r, M4& firstE, bool& haveE) {
    size_t matched = 0;
    const size_t n = std::min(l.draws.size(), r.draws.size());
    SlotCount slots[2][kSlotCount];
    size_t worldDiffers = 0, written = 0, unwritten = 0, onlyOne = 0, notRead = 0, clipPairs = 0;
    double rot = 0, trans = 0, spread = 0, worldTimesView = 0;
    Moves moves;
    std::vector<std::string> notes;
    size_t noted = 0;
    for (size_t i = 0; i < n; ++i) {
        const Draw &a = l.draws[i], &b = r.draws[i];
        if (a.vs != b.vs || a.ps != b.ps || a.kind != b.kind || a.count != b.count || a.start != b.start) continue;
        ++matched;
        for (int stage = 0; stage < 2; ++stage)
            for (int s = 0; s < kSlotCount; ++s) {
                const Window &wa = a.w[stage][s], &wb = b.w[stage][s];
                const uint8_t *da = Data(l, wa), *db = Data(r, wb);
                if (da && db)
                    Compare(slots[stage][s], s, da, wa.bytes, db, wb.bytes);
                else if (wa.buffer >= 0 || wb.buffer >= 0)
                    ++notRead;
            }
        const uint8_t *ca = Data(l, a.w[0][kCamera]), *cb = Data(r, b.w[0][kCamera]);
        const uint8_t *oa = Data(l, a.w[0][kObject]), *ob = Data(r, b.w[0][kObject]);
        if (!ca || !cb || !oa || !ob || a.w[0][kCamera].bytes < kCommon2Bytes || b.w[0][kCamera].bytes < kCommon2Bytes ||
            a.w[0][kObject].bytes < kCommon1Bytes || b.w[0][kObject].bytes < kCommon1Bytes)
            continue;
        const M4 viewL = Load(ca + kView), viewR = Load(cb + kView), projL = Load(ca + kProj), projR = Load(cb + kProj);
        M4 viewLi, projLi;
        if (!Inverse(viewL, viewLi) || !Inverse(projL, projLi)) continue;
        const M4 e = Mul(viewLi, viewR);
        if (!haveE) {
            firstE = e;
            haveE = true;
        }
        spread = std::max(spread, Distance(e, firstE, 0, 4));
        const bool world = memcmp(oa + kWorld, ob + kWorld, 64) != 0;
        worldDiffers += world;
        const M4 wvL = Load(oa + kWorldView), wvR = Load(ob + kWorldView), wvpL = Load(oa + kWvp), wvpR = Load(ob + kWvp);
        float screen[2];
        memcpy(screen, cb + kPixels, sizeof(screen));
        // The object's origin and points one unit along its axes.
        constexpr double kPoints[7][4] = {{0, 0, 0, 1}, {1, 0, 0, 1}, {-1, 0, 0, 1}, {0, 1, 0, 1},
                                          {0, -1, 0, 1}, {0, 0, 1, 1}, {0, 0, -1, 1}};
        double worst = 0;
        if (!Zero(wvL) && !Zero(wvR)) {
            ++written;
            const M4 made = Mul(wvL, e);
            rot = std::max(rot, Distance(made, wvR, 0, 3, 3));
            trans = std::max(trans, Distance(made, wvR, 3, 4, 3));
            worldTimesView = std::max(worldTimesView, Distance(Mul(Load(oa + kWorld), viewL), wvL, 3, 4, 3));
            for (const auto& p : kPoints) {
                double want[4], v[4], got[4];
                MulFloat(p, wvpR, want);
                MulFloat(p, made, v);
                MulFloat(v, projR, got);
                const double px = Pixels(want, got, screen);
                worst = std::max(worst, px);
                moves.view.push_back(px);
            }
        } else if (Zero(wvL) && Zero(wvR)) {
            ++unwritten;
        } else {
            ++onlyOne;
        }
        if (!Zero(wvpL) && !Zero(wvpR)) {
            ++clipPairs;
            const M4 toRight = Mul(Mul(projLi, e), projR);
            for (const auto& p : kPoints) {
                double want[4], q[4], got[4];
                MulFloat(p, wvpR, want);
                MulFloat(p, wvpL, q);
                MulFloat(q, toRight, got);
                const double px = Pixels(want, got, screen);
                worst = std::max(worst, px);
                moves.clip.push_back(px);
            }
        }
        if ((worst > kPixelNote || world) && ++noted <= 12) {
            char sum[40] = "";
            mvrvs::IsPatched(a.vs, sum);  // the address of a shader bound in this frame
            char line[256];
            snprintf(line, sizeof(line), "    draw %zu, %s(%u, %u), VS %s: moves by up to %.3f px%s; worldView's last row L (%.3f, %.3f, %.3f) R (%.3f, %.3f, %.3f)",
                     i, a.kind, a.count, a.start, sum[0] ? sum : "?", worst, world ? ", another world matrix" : "", wvL.m[3][0],
                     wvL.m[3][1], wvL.m[3][2], wvR.m[3][0], wvR.m[3][1], wvR.m[3][2]);
            notes.push_back(line);
        }
    }
    const size_t unpaired = l.draws.size() + r.draws.size() - 2 * matched;
    g_result.pairs += matched;
    g_result.unpaired += unpaired;
    Log("Eye constants (frame %llu): %s: draws outer L %zu, outer R %zu; %zu with the same shaders and arguments at the same place%s%s",
        (unsigned long long)g_probed, kTasks[task], l.draws.size(), r.draws.size(), matched,
        l.overflow || r.overflow ? "; the constants are over the copy limit, not read" : "",
        notRead ? "; some windows not read" : "");
    for (int stage = 0; stage < 2; ++stage)
        for (int s = 0; s < kSlotCount; ++s) {
            const SlotCount& c = slots[stage][s];
            if (!c.pairs) continue;
            std::string list;
            size_t shown = 0, other = 0;
            for (const auto& [at, f] : c.fields) {
                const Field* named = FieldAt(s, at);
                if (named && !named->camera) ++other;
                if (stage == 0 && s == kCamera) ++(named && named->camera ? g_result.cameraFields : g_result.otherFields);
                if (++shown > 24) continue;
                char item[128];
                if (named)
                    snprintf(item, sizeof(item), "%s%s in %zu", named->camera ? "" : "OTHER ", named->name, f.pairs);
                else
                    snprintf(item, sizeof(item), "c%u in %zu (%.6g / %.6g)", at / 16, f.pairs, f.l, f.r);
                list += (list.empty() ? "" : ", ") + std::string(item);
                if (named && !named->camera) {
                    snprintf(item, sizeof(item), " (%.6g / %.6g)", f.l, f.r);
                    list += item;
                }
            }
            if (shown > 24) list += ", and " + std::to_string(shown - 24) + " more";
            Log("  %s cb%u: %zu pairs, %zu equal%s%s%s%s", stage ? "PS" : "VS", kSlots[s], c.pairs, c.same,
                c.sizes ? ", some of another size" : "", list.empty() ? "" : "; differ: ", list.c_str(),
                (s == kCamera || s == kObject) && !list.empty() ? (other ? " -> NOT only camera fields" : " -> only camera fields") : "");
        }
    if (written || unwritten || clipPairs) {
        const double p99v = Percentile99(moves.view), p99c = Percentile99(moves.clip);
        const double maxV = moves.view.empty() ? 0 : moves.view.back(), maxC = moves.clip.empty() ? 0 : moves.clip.back();
        Log("  E = view_L^-1 * view_R: rows (%.6f %.6f %.6f) (%.6f %.6f %.6f) (%.6f %.6f %.6f), offset (%.6f %.6f %.6f) m; largest "
            "difference between draws %.2g", firstE.m[0][0], firstE.m[0][1], firstE.m[0][2], firstE.m[1][0], firstE.m[1][1],
            firstE.m[1][2], firstE.m[2][0], firstE.m[2][1], firstE.m[2][2], firstE.m[3][0], firstE.m[3][1], firstE.m[3][2], spread);
        Log("  worldView written in both eyes %zu, in neither %zu, in one %zu; worldView_R against worldView_L * E: rotation "
            "within %.2g, offset within %.2g m; world * view against worldView (left): offset within %.2g m; another world "
            "matrix in the right eye %zu", written, unwritten, onlyOne, rot, trans, worldTimesView, worldDiffers);
        Log("  the right eye's vertices move, position from worldView: up to %.4f px (99%%: %.4f); position from the left "
            "eye's clip position: up to %.4f px (99%%: %.4f)", maxV, p99v, maxC, p99c);
        for (const std::string& s : notes) LogRaw(s.c_str());
        if (noted > notes.size()) Log("    and %zu more draws", noted - notes.size());
        g_result.worldDiffers += worldDiffers;
        g_result.worldViews += written;
        g_result.worldViewError = std::max(g_result.worldViewError, trans);
        g_result.pixelsView = std::max(g_result.pixelsView, maxV);
        g_result.pixelsClip = std::max(g_result.pixelsClip, maxC);
        g_result.eSpread = std::max(g_result.eSpread, spread);
    }
}

// True when the report is out (or given up); false: the GPU is not done yet.
bool Report(ID3D11DeviceContext* c, bool wait) {
    bool ready = true;
    for (auto& eye : g_tasks)
        for (TaskData& t : eye) {
            if (!t.staging || t.data) continue;
            D3D11_MAPPED_SUBRESOURCE m{};
            const HRESULT hr = c->Map(t.staging, 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
            if (SUCCEEDED(hr))
                t.data = (const uint8_t*)m.pData;
            else if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
                ready = false;
        }
    if (!ready && ++g_waited < kMaxWait) return false;
    if (ready) {
        const int reports = g_result.reports;
        g_result = Result{};
        g_result.reports = reports + 1;
        M4 e{};
        bool haveE = false;
        const double t0 = NowMs();
        for (int t = 0; t < kTaskCount; ++t)
            if (!g_tasks[0][t].draws.empty() || !g_tasks[1][t].draws.empty()) {
                ReportTask(t, g_tasks[0][t], g_tasks[1][t], e, haveE);
                ReportReads(g_tasks[0][t], g_tasks[1][t]);
            }
        Log("Eye constants (frame %llu): report made in %.1f ms", (unsigned long long)g_probed, NowMs() - t0);
    } else {
        Log("Eye constants (frame %llu): the copies are not ready after %d frames, no report", (unsigned long long)g_probed, kMaxWait);
    }
    for (auto& eye : g_tasks)
        for (TaskData& t : eye)
            if (t.data) c->Unmap(t.staging, 0);
    ClearAll();
    return true;
}

ID3D11DeviceContext* Context() { return g_testCtx ? g_testCtx : gpu::Context(); }

}  // namespace

bool Probing() { return (drawprobe::g_armed.load(std::memory_order_relaxed) & drawprobe::EyeConsts) != 0; }

void OnFrameStart(ID3D11DeviceContext* imm) {
    ++g_frame;
    const int every = Cfg().eyeConstants;
    if (every != g_every) {
        g_every = every;
        g_next = 0;
        if (every)
            Log("Eye constants: a frame probed every %d s ([debug] eye_constants)", every);
        else
            Log("Eye constants: off");
    }
    if (g_fault || !imm || (!every && !g_pending && !Probing())) return;
    Guard("frame", [&] {
        if (Probing()) {
            drawprobe::Set(drawprobe::EyeConsts, false);
            g_now = nullptr;
            bool both = false;
            for (int t = 0; t < kTaskCount; ++t) both = both || (!g_tasks[0][t].draws.empty() && !g_tasks[1][t].draws.empty());
            if (both) {
                g_pending = true;
                g_waited = 0;
            } else {
                ClearAll();  // a menu or a loading screen: no eye groups
            }
        } else if (g_pending) {
            Report(imm, false);
        }
        const double now = NowMs();
        if (every && !g_pending && !Probing() && now >= g_next) {
            g_next = now + 1000.0 * every;
            g_probed = g_frame;
            drawprobe::Set(drawprobe::EyeConsts, true);
        }
    });
}

void TaskBegin(int eye, const char* name) {
    g_now = nullptr;
    if (!Probing() || g_fault || eye < 0 || eye > 1) return;
    for (int t = 0; t < kTaskCount; ++t)
        if (!strcmp(name, kTasks[t]) && g_tasks[eye][t].draws.empty()) g_now = &g_tasks[eye][t];
}

void TaskEnd() {
    if (!g_now) return;
    Guard("task", [&] {
        ID3D11DeviceContext* c = Context();
        if (c && g_now) CopyWindows(c, *g_now);
    });
    g_now = nullptr;
}

void NoteShader(const void* shader, const void* code, size_t len, bool test) {
    if ((!Cfg().eyeConstants && !test) || !shader || !code || !len) return;
    auto reads = std::make_shared<Reads>();
    if (!dxbc::ReadConstants(code, len, reads->constants)) return;
    uint32_t h[4];
    memcpy(h, (const uint8_t*)code + 4, sizeof(h));
    snprintf(reads->sum, sizeof(reads->sum), "%08x-%08x-%08x-%08x", h[0], h[1], h[2], h[3]);
    std::lock_guard lock(g_readsM);
    g_reads[shader] = std::move(reads);
}

void OnDraw(ID3D11DeviceContext* c, const char* draw, UINT count, UINT start) {
    if (!g_now || c != Context()) return;
    Guard("draw", [&] { Capture(c, draw, count, start); });
}

void Shutdown() {
    drawprobe::Set(drawprobe::EyeConsts, false);
    g_now = nullptr;
    Guard("Shutdown", [&] { ClearAll(); });
}

void TestArm(ID3D11DeviceContext* c) {
    g_testCtx = c;
    ClearAll();
    drawprobe::Set(drawprobe::EyeConsts, true);
}

Result TestReport() {
    drawprobe::Set(drawprobe::EyeConsts, false);
    g_result = Result{};
    Guard("test report", [&] { Report(g_testCtx, true); });
    g_testCtx = nullptr;
    return g_result;
}

}  // namespace qvfr::eyeconsts

namespace qvfr::drawprobe {

void OnDraw(ID3D11DeviceContext* c, void* caller, const char* draw, UINT count, UINT start) {
    srprobe::OnDraw(c, caller, draw);
    eyeconsts::OnDraw(c, draw, count, start);
}

}  // namespace qvfr::drawprobe
