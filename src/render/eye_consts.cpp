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
constexpr double kPixelNote = 0.5;     // a vertex moved further than this: the draw is listed
constexpr double kNearObject = 0.3;    // metres
constexpr UINT kMaxVertices = 8u << 20;      // bytes of a vertex buffer that is still copied for its bones
constexpr uint64_t kMaxMeshes = 32u << 20;   // bytes of a task's meshes
// Whether these follow the eye decides if one draw may use the left eye's for both: how often they are read and equal is
// reported even where nothing differs.
constexpr const char* kWatched[] = {"mirrorsVOffset", "mirror1Pos", "mirror2Pos", "mirror3Pos", "mirror4Pos", "ambientShadowStrength",
                                    "distancefadeparams", "emissionControl", "frameTransition", "frameA", "frameB", "dustiness",
                                    "angularVelocity", "axialRotation"};
constexpr UINT kBoneBytes = 48, kInstanceBytes = 64;  // an entry of boneTransforms, InstanceData
constexpr size_t kMaxCandidates = 250000;    // left times right draws of one mesh; above: paired by their place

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
constexpr UINT kView = 0, kProj = 128, kPixels = 464, kCameraPos = 736, kWvp = 0, kWorld = 80, kWorldView = 144;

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
    // The mesh; the windows only for a shader that reads bones.
    const void *indexBuffer = nullptr, *vertexBuffer = nullptr;  // only compared
    INT base = 0;
    UINT instances = 1;
    Window index, vertex;
    UINT indexSize = 0, stride = 0, boneAt = 0;  // boneAt: BLENDINDICES in the vertex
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
    uint64_t meshBytes = 0;
    std::set<std::pair<const void*, UINT>> meshes;  // vertex buffers counted in meshBytes
};

struct Reads {
    std::vector<dxbc::ConstantRead> constants;
    char sum[40] = "?";  // the DXBC checksum
    bool bones = false;  // reads bones by index
};
std::mutex g_readsM;
std::unordered_map<const void*, std::shared_ptr<const Reads>> g_reads;  // by shader
struct BoneElement {
    UINT slot, at;
};
std::unordered_map<const void*, BoneElement> g_layouts;  // by input layout: its BLENDINDICES of four bytes
bool g_layoutNoted = false;  // a BLENDINDICES of another kind is in the log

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

std::shared_ptr<const Reads> ReadsOf(const void* shader) {
    std::lock_guard lock(g_readsM);
    const auto it = g_reads.find(shader);
    return it == g_reads.end() ? nullptr : it->second;
}

// The number of `b` among the task's buffers, which takes over the reference.
int BufferIndex(TaskData& t, ID3D11Buffer* b) {
    const auto it = std::find(t.buffers.begin(), t.buffers.end(), b);
    if (it != t.buffers.end()) {
        b->Release();
        return (int)(it - t.buffers.begin());
    }
    D3D11_BUFFER_DESC bd{};
    b->GetDesc(&bd);
    t.buffers.push_back(b);
    t.sizes.push_back(bd.ByteWidth);
    return (int)t.buffers.size() - 1;
}

// The indices of the draw and the vertices they may name.
void CaptureMesh(ID3D11DeviceContext* c, TaskData& t, Draw& d, UINT first) {
    ID3D11InputLayout* layout = nullptr;
    c->IAGetInputLayout(&layout);
    if (!layout) return;
    BoneElement bone{};
    bool known = false;
    {
        std::lock_guard lock(g_readsM);
        const auto it = g_layouts.find(layout);
        known = it != g_layouts.end();
        if (known) bone = it->second;
    }
    layout->Release();
    if (!known) return;
    ID3D11Buffer *ib = nullptr, *vb = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT indexAt = 0, vertexAt = 0;
    c->IAGetIndexBuffer(&ib, &format, &indexAt);
    c->IAGetVertexBuffers(bone.slot, 1, &vb, &d.stride, &vertexAt);
    if (!ib || !vb) {
        if (ib) ib->Release();
        if (vb) vb->Release();
        return;
    }
    d.indexSize = format == DXGI_FORMAT_R16_UINT ? 2 : 4;
    d.boneAt = bone.at;
    d.index.buffer = BufferIndex(t, ib);
    d.vertex.buffer = BufferIndex(t, vb);
    const UINT indices = t.sizes[d.index.buffer], vertices = t.sizes[d.vertex.buffer];
    d.index.at = std::min(indexAt + first * d.indexSize, indices);
    d.index.bytes = std::min(d.count * d.indexSize, indices - d.index.at);
    d.vertex.at = std::min(vertexAt, vertices);
    d.vertex.bytes = vertices - d.vertex.at;
    const bool counted = t.meshes.count({vb, d.vertex.at}) != 0;
    const uint64_t more = d.index.bytes + (counted ? 0 : d.vertex.bytes);
    if (d.vertex.bytes > kMaxVertices || t.meshBytes + more > kMaxMeshes) {
        d.index = d.vertex = Window{};
        return;
    }
    t.meshBytes += more;
    t.meshes.insert({vb, d.vertex.at});
}

void Capture(ID3D11DeviceContext* c, const char* kind, UINT count, UINT start, UINT firstIndex, INT base) {
    TaskData& t = *g_now;
    ID3D11DeviceContext1* c1 = nullptr;
    c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1);
    if (!c1) return;
    Draw d;
    d.kind = kind;
    d.count = count;
    d.start = start;
    d.base = base;
    if (strstr(kind, "Instanced")) d.instances = start;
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
            Window& w = d.w[stage][s];
            w.buffer = BufferIndex(t, b);
            const UINT size = t.sizes[(size_t)w.buffer];
            w.at = std::min(first * 16, size);
            w.bytes = std::min(num * 16, size - w.at);
        }
    ID3D11Buffer *ib = nullptr, *vb = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT stride = 0, at = 0;
    c->IAGetIndexBuffer(&ib, &format, &at);
    c->IAGetVertexBuffers(0, 1, &vb, &stride, &at);
    d.indexBuffer = ib;
    d.vertexBuffer = vb;
    if (ib) ib->Release();
    if (vb) vb->Release();
    const auto reads = d.vs ? ReadsOf(d.vs) : nullptr;
    if (reads && reads->bones && strstr(kind, "Indexed")) CaptureMesh(c, t, d, firstIndex);
    t.draws.push_back(d);
    c1->Release();
}

// The windows of the task that ended into one staging buffer.
void CopyWindows(ID3D11DeviceContext* c, TaskData& t) {
    std::vector<Run> all;
    auto add = [&](const Window& w) {
        if (w.buffer >= 0 && w.bytes) all.push_back({w.buffer, w.at, w.at + w.bytes, 0});
    };
    for (const Draw& d : t.draws) {
        for (const auto& stage : d.w)
            for (const Window& w : stage) add(w);
        add(d.index);
        add(d.vertex);
    }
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
    // The last run that begins at or before the window; they are sorted.
    const auto after = std::upper_bound(t.runs.begin(), t.runs.end(), std::pair(w.buffer, w.at),
                                        [](const std::pair<int, UINT>& at, const Run& r) { return at < std::pair(r.buffer, r.begin); });
    if (after == t.runs.begin()) return nullptr;
    const Run& r = after[-1];
    return r.buffer == w.buffer && w.at + w.bytes <= r.end ? t.data + r.to + (w.at - r.begin) : nullptr;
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
    bool wvp = false, worldView = false;  // the vertex shader reads worldViewProj, worldView
    int run = 0;                          // the camera in use (CameraRun)
    const std::vector<UINT>* bones = nullptr;  // the bones the mesh uses, null: not known
};

// Draws in a row that use one camera (slot 12). The engine binds slot 12 only to a stage whose shader reads it, so a stage
// that does not read it may still hold the window of an earlier camera: only windows that are read count.
struct CameraRun {
    size_t first = 0, last = 0, draws = 0;  // draws: those that read the camera
    const uint8_t* data = nullptr;
    std::set<std::pair<int, UINT>> windows;  // buffer, offset
};

struct Task {
    const TaskData* t = nullptr;
    std::vector<ReadDraw> draws;
    std::vector<CameraRun> runs;
    size_t mixed = 0, stale = 0;  // draws whose stages read two cameras, whose unread window is another camera's
    size_t noMesh = 0;            // draws with bones whose mesh was not read
    std::map<std::tuple<int, UINT, UINT, int, UINT, INT>, std::vector<UINT>> bones;  // by mesh
};

// The bones a mesh's vertices name (BLENDINDICES), sorted. The weights are not looked at.
bool MeshBones(const TaskData& t, const Draw& d, std::vector<UINT>& out) {
    const uint8_t *index = Data(t, d.index), *vertex = Data(t, d.vertex);
    if (!index || !vertex || !d.indexSize || !d.stride) return false;
    std::set<UINT> bones;
    UINT last = ~0u;
    for (UINT i = 0; i + d.indexSize <= d.index.bytes; i += d.indexSize) {
        UINT v = 0;
        memcpy(&v, index + i, d.indexSize);
        if (v == last) continue;
        last = v;
        const long long at = ((long long)v + d.base) * d.stride + d.boneAt;
        if (at < 0 || at + 4 > (long long)d.vertex.bytes) return false;
        for (int k = 0; k < 4; ++k) bones.insert(vertex[at + k]);
    }
    out.assign(bones.begin(), bones.end());
    return !out.empty();
}

bool SameCamera(const uint8_t* a, const uint8_t* b) {
    for (const Field& f : kCommon2)
        if (f.camera && strncmp(f.name, "prev", 4) && memcmp(a + f.at, b + f.at, f.at == kCameraPos ? 12 : f.size)) return false;
    return !memcmp(a + kPixels, b + kPixels, 16);
}

void ReadTask(const TaskData& t, Task& out) {
    out.t = &t;
    for (size_t i = 0; i < t.draws.size(); ++i) {
        ReadDraw r;
        r.d = &t.draws[i];
        r.index = i;
        const void* shaders[2] = {r.d->vs, r.d->ps};
        const uint8_t* camera[2] = {};
        bool reads[2] = {}, bones = false;
        for (int stage = 0; stage < 2; ++stage) {
            r.reads[stage] = shaders[stage] ? ReadsOf(shaders[stage]) : nullptr;
            const Window& w = r.d->w[stage][kCamera];
            camera[stage] = w.bytes >= kCommon2Bytes ? Data(t, w) : nullptr;
            if (!r.reads[stage]) continue;
            for (const auto& c : r.reads[stage]->constants) {
                const Field* f = c.slot == 13 ? FieldAt(kObject, c.at) : nullptr;
                reads[stage] = reads[stage] || c.slot == 12;
                r.wvp = r.wvp || (stage == 0 && f && f->at == kWvp);
                r.worldView = r.worldView || (stage == 0 && f && f->at == kWorldView);
            }
            bones = bones || r.reads[stage]->bones;
        }
        for (int stage = 0; stage < 2; ++stage) {
            if (!reads[stage] || !camera[stage]) continue;
            if (out.runs.empty() || !SameCamera(out.runs.back().data, camera[stage])) {
                out.runs.push_back({});
                out.runs.back().first = i;
                out.runs.back().data = camera[stage];
            }
            CameraRun& run = out.runs.back();
            if (!run.draws || run.last != i) ++run.draws;
            run.last = i;
            run.windows.insert({r.d->w[stage][kCamera].buffer, r.d->w[stage][kCamera].at});
        }
        out.mixed += reads[0] && reads[1] && camera[0] && camera[1] && !SameCamera(camera[0], camera[1]);
        r.run = std::max(0, (int)out.runs.size() - 1);
        for (int stage = 0; stage < 2; ++stage)
            if (!reads[stage] && camera[stage] && !out.runs.empty() && !SameCamera(camera[stage], out.runs.back().data)) {
                ++out.stale;
                break;
            }
        if (bones) {
            const Draw& d = *r.d;
            const auto key = std::make_tuple(d.index.buffer, d.index.at, d.index.bytes, d.vertex.buffer, d.vertex.at, d.base);
            auto it = out.bones.find(key);
            if (it == out.bones.end()) {
                std::vector<UINT> list;
                if (!MeshBones(t, d, list)) list.clear();
                it = out.bones.emplace(key, std::move(list)).first;
            }
            r.bones = it->second.empty() ? nullptr : &it->second;
            out.noMesh += !r.bones;
        }
        out.draws.push_back(std::move(r));
    }
}

// A constant that differs between the two draws of a pair.
struct ConstantDiff {
    size_t draws = 0;
    double most = 0;
    float l = 0, r = 0;  // where it is largest
    size_t lastDraw = SIZE_MAX;
};
using Diffs = std::map<std::string, ConstantDiff>;

// The constants two draws read, without the eye's camera fields: the mean difference of a number, 0 .. 1. Of an array read
// by index only the entries the draw uses count. `diffs` gets what differs, `unused` whether entries not used differ.
double Differ(const TaskData& tl, const ReadDraw& l, const TaskData& tr, const ReadDraw& r, Diffs* diffs, bool* unused) {
    double sum = 0;
    size_t numbers = 0;
    for (int stage = 0; stage < 2; ++stage) {
        if (!l.reads[stage]) continue;
        for (const auto& c : l.reads[stage]->constants) {
            const int s = SlotIndex(c.slot);
            const Field* f = s < 0 ? nullptr : FieldAt(s, c.at);
            if (s < 0 || (f && f->camera)) continue;
            const Window &wl = l.d->w[stage][s], &wr = r.d->w[stage][s];
            const uint8_t *pl = Data(tl, wl), *pr = Data(tr, wr);
            const bool bones = c.indexed && c.name.find("oneTransforms") != std::string::npos;
            const bool instances = c.indexed && c.name.find("InstanceData") != std::string::npos;
            const UINT entry = bones ? kBoneBytes : instances ? kInstanceBytes : c.bytes;
            auto used = [&](UINT i) {
                if (bones) return !l.bones || std::binary_search(l.bones->begin(), l.bones->end(), i);
                return !instances || i < l.d->instances;
            };
            const bool entries = bones || instances;
            for (UINT at = 0; at + 4 <= c.bytes; at += 4) {
                if (entries && !unused && at % entry == 0 && !used(at / entry)) {
                    at += entry - 4;
                    continue;
                }
                auto value = [&](const uint8_t* p, const Window& w) {
                    float v = 0;  // past the window the shader reads 0
                    if (p && c.at + at + 4 <= w.bytes) memcpy(&v, p + c.at + at, 4);
                    return v;
                };
                const float a = value(pl, wl), b = value(pr, wr);
                const bool same = !memcmp(&a, &b, 4);
                if (!used(at / entry) || (entries && !(c.lanes >> (at % entry / 4) & 1))) {
                    if (unused && !same) *unused = true;
                    continue;
                }
                ++numbers;
                if (same) continue;
                const double d = std::isfinite(a) && std::isfinite(b) ? std::fabs((double)a - b) : 1e30;
                sum += std::min(1.0, d);
                if (!diffs) continue;
                std::string name = (stage ? "PS " : "VS ") + (c.name.empty() ? "cb" + std::to_string(c.slot) + " c" + std::to_string(c.at / 16) : c.name);
                if (entries)
                    name += "[]._m" + std::to_string(at % entry / 16) + std::to_string(at % 16 / 4) + (bones && !l.bones ? " (mesh not read)" : "");
                ConstantDiff& x = (*diffs)[name];
                if (x.lastDraw != l.index) {
                    ++x.draws;
                    x.lastDraw = l.index;
                }
                if (d >= x.most) {
                    x.most = d;
                    x.l = a;
                    x.r = b;
                }
            }
        }
    }
    return numbers ? sum / numbers : 0;
}

// The non-camera constants a draw reads, by the name Differ gives them, once per draw. zeros: draws in which it is all zero in
// both eyes, so its equality says nothing (`differ`: what is not equal in this draw).
struct ReadCount {
    size_t draws = 0, zeros = 0;
};
void CountReads(const TaskData& t, const ReadDraw& d, const Diffs& differ, std::map<std::string, ReadCount>& read) {
    std::map<std::string, bool> names;  // by name: a number that is not zero
    for (int stage = 0; stage < 2; ++stage) {
        if (!d.reads[stage]) continue;
        for (const auto& c : d.reads[stage]->constants) {
            const int s = SlotIndex(c.slot);
            const Field* f = s < 0 ? nullptr : FieldAt(s, c.at);
            if (s < 0 || (f && f->camera) || c.name.empty()) continue;
            bool& some = names[(stage ? "PS " : "VS ") + c.name];
            const Window& w = d.d->w[stage][s];
            const uint8_t* p = Data(t, w);
            for (UINT at = c.at; p && at < c.at + c.bytes && at < w.bytes; ++at) some = some || p[at];
        }
    }
    for (const auto& [n, some] : names) {
        ReadCount& r = read[n];
        ++r.draws;
        r.zeros += !some && !differ.count(n);
    }
}

// worldViewProj of the right eye from the left eye's, as the shader patch makes it.
M4 RightClip(const M4& left, const dxbc::EyeMatrices& m) {
    M4 got;
    for (int i = 0; i < 4; ++i)
        for (int c = 0; c < 4; ++c) {
            float v = 0;
            for (int k = 0; k < 4; ++k) v += (float)left.m[i][k] * m.clip[c][k];
            got.m[i][c] = i == 3 ? v + m.clipOffset[c] : v;
        }
    return got;
}

bool Object(const TaskData& t, const ReadDraw& d, UINT at, M4& out) {
    const Window& w = d.d->w[0][kObject];
    const uint8_t* p = w.bytes >= at + 64 ? Data(t, w) : nullptr;
    if (p) out = Load(p + at);
    return p != nullptr;
}

// How far the right draw's object is from where the patch's matrices put the left draw's: the largest difference of a
// number of the matrix, about metres. Draws that read no object matrix: 0.
double Apart(const TaskData& tl, const ReadDraw& l, const TaskData& tr, const ReadDraw& r, const dxbc::EyeMatrices* m) {
    M4 a, b;
    if (m && l.wvp && Object(tl, l, kWvp, a) && Object(tr, r, kWvp, b)) {
        const M4 got = RightClip(a, *m);
        double d = 0;
        for (int i = 0; i < 4; ++i)
            for (const int c : {0, 1, 3}) d = std::max(d, std::fabs(got.m[i][c] - b.m[i][c]));
        return std::isfinite(d) ? d : 1e30;
    }
    if (m && l.worldView && Object(tl, l, kWorldView, a) && Object(tr, r, kWorldView, b)) {
        double d = 0;
        for (int i = 0; i < 4; ++i)
            for (int c = 0; c < 3; ++c) {
                double v = i == 3 ? m->view[c][3] : 0;
                for (int k = 0; k < 3; ++k) v += a.m[i][k] * m->view[c][k];
                d = std::max(d, std::fabs(v - b.m[i][c]));
            }
        return std::isfinite(d) ? d : 1e30;
    }
    return 0;
}

std::string CameraText(const uint8_t* p) {
    const M4 proj = Load(p + kProj);
    float pixels[4], size[4], jitter[4], frustum[4];
    memcpy(pixels, p + kPixels, 16);
    memcpy(size, p + 384, 16);
    memcpy(frustum, p + 400, 16);
    memcpy(jitter, p + 944, 16);
    const double a = proj.m[2][2], b = proj.m[3][2];
    char s[400];
    snprintf(s, sizeof(s), "projection scale (%.6g, %.6g), shift (%.7g, %.7g), depth %.8g * z %+.6g (0 at %.4g m, 1 at %.4g m), last row "
             "(%.3g, %.3g, %.3g); viewportPixelDimensions (%g, %g, %g, %g), screenSpaceDimensions (%g, %g, %g, %g), frustumDimensions "
             "(%g, %g, %g, %g), cameraJitter (%g, %g)", proj.m[0][0], proj.m[1][1], proj.m[2][0], proj.m[2][1], a, b, a ? -b / a : 0.0,
             a != 1 ? b / (1 - a) : 0.0, proj.m[3][0], proj.m[3][1], proj.m[3][3], pixels[0], pixels[1], pixels[2], pixels[3], size[0],
             size[1], size[2], size[3], frustum[0], frustum[1], frustum[2], frustum[3], jitter[0], jitter[1]);
    return s;
}

std::string DrawText(const ReadDraw& d) {
    char s[200];
    snprintf(s, sizeof(s), "%s(%u, %u), VS %s PS %s", d.d->kind, d.d->count, d.d->start, SumOf(d.reads[0]), SumOf(d.reads[1]));
    return s;
}

void ReportCameras(const Task& l, const Task& r, const std::vector<dxbc::EyeMatrices>& eyes, const std::vector<bool>& made) {
    std::string at[2];
    for (int e = 0; e < 2; ++e)
        for (const CameraRun& run : (e ? r : l).runs) at[e] += (at[e].empty() ? "" : ", ") + std::to_string(run.first);
    std::vector<const uint8_t*> different;
    std::map<std::pair<int, UINT>, std::set<size_t>> windows;
    for (const CameraRun& run : l.runs) {
        size_t k = 0;
        while (k < different.size() && !SameCamera(different[k], run.data)) ++k;
        if (k == different.size()) different.push_back(run.data);
        for (const auto& w : run.windows) windows[w].insert(k);
    }
    size_t shared = 0;
    for (const auto& w : windows) shared += w.second.size() > 1;
    Log("  cameras the shaders read: %zu different in %zu runs of draws, from draw %s (right eye: %s); %zu windows of slot 12, %zu "
        "of them with two cameras; draws reading two cameras %zu, with an unread window of another camera %zu", different.size(),
        l.runs.size(), at[0].c_str(), at[1].c_str(), windows.size(), shared, l.mixed, l.stale);
    for (size_t k = 0; k < l.runs.size() && k < 6; ++k) {
        const CameraRun& run = l.runs[k];
        double apart = 0;
        for (int i = 0; i < 4 && made[k] && made[0]; ++i) {
            for (int j = 0; j < 4; ++j) apart = std::max(apart, (double)std::fabs(eyes[k].clip[i][j] - eyes[0].clip[i][j]));
            apart = std::max(apart, (double)std::fabs(eyes[k].clipOffset[i] - eyes[0].clipOffset[i]));
        }
        std::string fields;
        for (const Field& f : kCommon2)
            if (k && memcmp(run.data + f.at, l.runs[0].data + f.at, f.size)) fields += std::string(fields.empty() ? "" : ", ") + f.name;
        LogRaw(("    camera run " + std::to_string(k) + ": draws " + std::to_string(run.first) + ".." + std::to_string(run.last) + ", read by " +
                std::to_string(run.draws) + ", first " + DrawText(l.draws[run.first])).c_str());
        LogRaw(("      left: " + CameraText(run.data)).c_str());
        if (k < r.runs.size()) LogRaw(("      right: " + CameraText(r.runs[k].data)).c_str());
        char s[160];
        snprintf(s, sizeof(s), "      the patch's object matrices %s, largest difference to run 0's %.3g", made[k] ? "made" : "NOT made", apart);
        LogRaw((s + (k ? "; other than in run 0: " + (fields.empty() ? "nothing" : fields) : std::string())).c_str());
    }
}

// The draws of a task by what their shaders read.
void ReportReads(const TaskData& tl, const TaskData& tr) {
    Task l, r;
    ReadTask(tl, l);
    ReadTask(tr, r);
    size_t unknown = 0;
    for (const ReadDraw& d : l.draws) unknown += !d.reads[0] || (d.d->ps && !d.reads[1]);
    if (unknown == l.draws.size()) {
        if (!g_testCtx) Log("  what the shaders read is not known: set [debug] eye_constants before the game starts");
        return;
    }
    // The k-th camera of the left eye belongs to the k-th of the right eye.
    std::vector<dxbc::EyeMatrices> eyes(l.runs.size());
    std::vector<bool> made(l.runs.size());
    for (size_t k = 0; k < l.runs.size() && k < r.runs.size(); ++k) {
        const uint8_t *a = l.runs[k].data, *b = r.runs[k].data;
        made[k] = dxbc::MakeEyeMatrices((const float*)(a + kView), (const float*)(a + kProj), (const float*)(b + kView),
                                        (const float*)(b + kProj), eyes[k]);
    }
    auto eyeOf = [&](const ReadDraw& d) { return (size_t)d.run < made.size() && made[d.run] ? &eyes[d.run] : nullptr; };

    // Pairs: draws with the same shaders, arguments and mesh, the ones whose object and constants fit best.
    using Key = std::tuple<const void*, const void*, std::string, UINT, UINT, const void*, const void*, INT>;
    auto keyOf = [](const ReadDraw& d) {
        return Key(d.d->vs, d.d->ps, d.d->kind, d.d->count, d.d->start, d.d->indexBuffer, d.d->vertexBuffer, d.d->base);
    };
    std::map<Key, std::pair<std::vector<size_t>, std::vector<size_t>>> groups;
    for (const ReadDraw& d : l.draws) groups[keyOf(d)].first.push_back(d.index);
    for (const ReadDraw& d : r.draws) groups[keyOf(d)].second.push_back(d.index);
    struct Candidate {
        double cost;
        size_t a, b;
    };
    std::vector<int> pair(l.draws.size(), -1);
    std::vector<Candidate> all;
    for (const auto& [key, g] : groups) {
        all.clear();
        const bool large = g.first.size() * g.second.size() > kMaxCandidates;
        for (size_t i = 0; i < g.first.size(); ++i)
            for (size_t j = 0; j < g.second.size(); ++j) {
                if (large && i != j) continue;
                const ReadDraw &a = l.draws[g.first[i]], &b = r.draws[g.second[j]];
                double cost = 0;
                if (g.first.size() > 1 || g.second.size() > 1)
                    cost = Apart(tl, a, tr, b, eyeOf(a)) + Differ(tl, a, tr, b, nullptr, nullptr);
                all.push_back({cost + 1e-9 * std::fabs((double)i - (double)j), a.index, b.index});
            }
        std::sort(all.begin(), all.end(), [](const Candidate& a, const Candidate& b) { return std::tie(a.cost, a.a, a.b) < std::tie(b.cost, b.a, b.b); });
        std::set<size_t> taken;
        for (const Candidate& c : all)
            if (pair[c.a] < 0 && taken.insert(c.b).second) pair[c.a] = (int)c.b;
    }

    size_t alone = 0, equal = 0, moved = 0, onlyUnused = 0, noted = 0, objects = 0;
    Diffs diffs;
    std::map<std::string, size_t> kinds, single;
    std::map<std::string, ReadCount> read;
    std::vector<double> moves, movesAway, movesFirst;
    std::vector<std::string> notes;
    double apart = 0;
    for (const ReadDraw& a : l.draws) {
        if (pair[a.index] < 0) {
            ++alone;
            ++single[DrawText(a)];
            continue;
        }
        const ReadDraw& b = r.draws[pair[a.index]];
        moved += a.index != b.index;
        Diffs own;
        bool unused = false;
        Differ(tl, a, tr, b, &own, &unused);
        CountReads(tl, a, own, read);
        equal += own.empty();
        onlyUnused += own.empty() && unused;
        if (!own.empty()) {
            std::string line = std::string("VS ") + SumOf(a.reads[0]) + " PS " + SumOf(a.reads[1]) + ":", last;
            for (const auto& [name, d] : own) {
                ConstantDiff& x = diffs[name];
                ++x.draws;
                if (d.most >= x.most) {
                    x.most = d.most;
                    x.l = d.l;
                    x.r = d.r;
                }
                const std::string field = name.substr(0, name.find("[]"));
                if (field != last) line += " " + field;
                last = field;
            }
            ++kinds[line];
        }
        // The right eye's vertices with the shader patch's matrices.
        M4 left, right;
        const dxbc::EyeMatrices* m = eyeOf(a);
        if (!m || !a.wvp || !Object(tl, a, kWvp, left) || !Object(tr, b, kWvp, right)) continue;
        ++objects;
        const M4 got = RightClip(left, *m), first = made[0] ? RightClip(left, eyes[0]) : got;
        float screen[2];
        memcpy(screen, r.runs[a.run].data + kPixels, sizeof(screen));
        constexpr double kPoints[7][4] = {{0, 0, 0, 1}, {1, 0, 0, 1}, {-1, 0, 0, 1}, {0, 1, 0, 1},
                                          {0, -1, 0, 1}, {0, 0, 1, 1}, {0, 0, -1, 1}};
        double worst = 0, away = 0, worstFirst = 0;
        for (const auto& p : kPoints) {
            double want[4], have[4];
            MulFloat(p, right, want);
            MulFloat(p, got, have);
            const double px = Pixels(want, have, screen);
            worst = std::max(worst, px);
            if (want[3] >= kNearObject) away = std::max(away, px);
            MulFloat(p, first, have);
            worstFirst = std::max(worstFirst, Pixels(want, have, screen));
        }
        const double off = Apart(tl, a, tr, b, m);
        apart = std::max(apart, off);
        moves.push_back(worst);
        movesAway.push_back(away);
        movesFirst.push_back(worstFirst);
        if (worst > kPixelNote && ++noted <= 8) {
            char line[200];
            snprintf(line, sizeof(line), "    draw %zu (right eye %zu, of %zu alike): %.3f px, matrix off by %.3g, %.2f m away; ", a.index, b.index,
                     groups[keyOf(a)].first.size(), worst, off, right.m[3][3]);
            notes.push_back(line + DrawText(a));
        }
    }
    const double p99 = Percentile99(moves), most = moves.empty() ? 0 : moves.back();
    const double p99Away = Percentile99(movesAway), mostAway = movesAway.empty() ? 0 : movesAway.back();
    Percentile99(movesFirst);
    const double mostFirst = movesFirst.empty() ? 0 : movesFirst.back();
    Log("  by what the shaders read: %zu of %zu draws paired (%zu at another place in the list); all constants used equal in %zu "
        "(in %zu of them array entries the draw does not use differ), some differ in %zu; %zu without a pair, %zu with an unknown "
        "shader, %zu with bones whose mesh was not read", l.draws.size() - alone, l.draws.size(), moved, equal, onlyUnused,
        l.draws.size() - alone - equal, alone, unknown, l.noMesh);
    Log("  the right eye's vertices with the shader patch's matrices: up to %.4f px (99%%: %.4f), %.1f m away or more up to %.4f px "
        "(99%%: %.4f), with the first camera's matrices up to %.4f px, in %zu draws; matrices off by up to %.3g", most, p99,
        kNearObject, mostAway, p99Away, mostFirst, objects, apart);
    for (const std::string& n : notes) LogRaw(n.c_str());
    if (noted > notes.size()) Log("    and %zu more draws", noted - notes.size());
    ReportCameras(l, r, eyes, made);
    for (const auto& [name, d] : diffs) {
        char line[200];
        snprintf(line, sizeof(line), "    differs: %s in %zu draws, by up to %.3g (%.7g / %.7g)", name.c_str(), d.draws, d.most, d.l, d.r);
        LogRaw(line);
    }
    for (const auto& [name, n] : read) {
        const std::string field = name.substr(3, name.find('[') == std::string::npos ? std::string::npos : name.find('[') - 3);
        if (std::none_of(std::begin(kWatched), std::end(kWatched), [&](const char* w) { return field == w; })) continue;
        const auto d = diffs.find(name);
        const size_t differ = d == diffs.end() ? 0 : d->second.draws;
        const size_t alike = n.draws - std::min(n.draws, differ + n.zeros);
        char line[240];
        snprintf(line, sizeof(line), "    of the eye or not: %s read in %zu draws, equal in both eyes in %zu (and all zero in %zu more), difference up to %.3g",
                 name.c_str(), n.draws, alike, n.zeros, differ ? d->second.most : 0.0);
        LogRaw(line);
        g_result.watchedReads += n.draws;
        g_result.watchedEqual += alike;
    }
    auto list = [](const std::map<std::string, size_t>& lines, const char* what) {
        std::vector<std::pair<size_t, std::string>> v;
        for (const auto& [line, n] : lines) v.push_back({n, line});
        std::sort(v.begin(), v.end(), std::greater<>());
        for (size_t i = 0; i < v.size() && i < 12; ++i) LogRaw(("    " + std::to_string(v[i].first) + " x " + what + v[i].second).c_str());
        if (v.size() > 12) Log("    and %zu more kinds", v.size() - 12);
    };
    list(kinds, "");
    list(single, "without a pair: ");
    g_result.readPairs += l.draws.size() - alone;
    g_result.readEqual += equal;
    g_result.readUnused += onlyUnused;
    g_result.readMoved += moved;
    g_result.readAlone += alone;
    g_result.readNoMesh += l.noMesh;
    g_result.readDiffs += diffs.size();
    g_result.cameras = std::max(g_result.cameras, l.runs.size());
    g_result.stale += l.stale;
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
    for (const auto& c : reads->constants) reads->bones = reads->bones || (c.indexed && c.name.find("oneTransforms") != std::string::npos);
    std::lock_guard lock(g_readsM);
    g_reads[shader] = std::move(reads);
}

void NoteLayout(const void* layout, const D3D11_INPUT_ELEMENT_DESC* e, UINT n, bool test) {
    if ((!Cfg().eyeConstants && !test) || !layout) return;
    std::lock_guard lock(g_readsM);
    g_layouts.erase(layout);
    for (UINT i = 0; i < n; ++i)
        if (!_stricmp(e[i].SemanticName, "BLENDINDICES") && !e[i].SemanticIndex && e[i].AlignedByteOffset != D3D11_APPEND_ALIGNED_ELEMENT &&
            (e[i].Format == DXGI_FORMAT_R8G8B8A8_UINT || e[i].Format == DXGI_FORMAT_R8G8B8A8_SINT))
            g_layouts[layout] = {e[i].InputSlot, e[i].AlignedByteOffset};
        else if (!_stricmp(e[i].SemanticName, "BLENDINDICES") && !g_layoutNoted) {
            g_layoutNoted = true;
            Log("Eye constants: BLENDINDICES of format %d at offset %d: these meshes' bones are not read", (int)e[i].Format, (int)e[i].AlignedByteOffset);
        }
}

void OnDraw(ID3D11DeviceContext* c, const char* draw, UINT count, UINT start, UINT firstIndex, INT base) {
    if (!g_now || c != Context()) return;
    Guard("draw", [&] { Capture(c, draw, count, start, firstIndex, base); });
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

void OnDraw(ID3D11DeviceContext* c, void* caller, const char* draw, UINT count, UINT start, UINT firstIndex, INT base) {
    srprobe::OnDraw(c, caller, draw);
    eyeconsts::OnDraw(c, draw, count, start, firstIndex, base);
}

}  // namespace qvfr::drawprobe
