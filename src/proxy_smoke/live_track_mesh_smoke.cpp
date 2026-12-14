// --live-track-mesh [dir]: the live track section mesh fix (live_track_mesh.h) without SteamVR, a GPU and the proxy DLL.
// - A made-up hill: two roads at different heights in one section, the game's fill-in (the average of the nearest track
//   points in four directions) between them. In all three levels of detail no triangle without data is left, no other
//   triangle goes, no height of a vertex with data changes and no kept triangle rises above the road next to it.
// - The same section through the hooks, on fake engine functions with the engine's argument and field layout; also with
//   the fix off and, last, with heights that are not the points' (the positions must stay as they are).
// - The switch while driving: with test_key set a section has both meshes, live_track_fix picks the one drawn, an update
//   reaches both and the release frees both.
// - dir: meshes saved from a capture (<name>_pos.bin, _att.bin, _idx.bin); the result goes to <name>_pos_fixed.bin and
//   <name>_idx_fixed.bin.
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "common.h"
#include "live_track_mesh.h"

namespace {

using namespace qvfr;
namespace fs = std::filesystem;

int g_bad = 0;
void Check(bool ok, const char* what) {
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_bad;
}

constexpr int kRows = 40, kColumns = 31;
constexpr float kLow = 10.0f, kHigh = 16.0f;

// The engine's live track point: the height at +0xc.
struct Point {
    uint8_t head[0xc];
    float height;
    uint8_t rest[0x20];
};
static_assert(sizeof(Point) == 0x30);

struct Mesh {
    std::vector<float> pos;
    std::vector<uint8_t> valid;
    std::vector<Point> points;
};

// Roads in columns 4..9 (low) and 20..25 (high), both climbing along the section; the rest has no data.
Mesh Hill() {
    Mesh m;
    const size_t n = (size_t)kRows * kColumns;
    m.pos.resize(n * 3);
    m.valid.resize(n);
    m.points.resize(n);
    auto road = [](int z, int x) {
        return x >= 4 && x <= 9 ? kLow + z * 0.05f : x >= 20 && x <= 25 ? kHigh + z * 0.05f : 0.0f;
    };
    for (int z = 0; z < kRows; ++z) {
        for (int x = 0; x < kColumns; ++x) {
            const size_t i = (size_t)z * kColumns + x;
            float y = road(z, x);
            m.valid[i] = y > 0;
            if (!m.valid[i]) {
                float sum = 0;
                int hits = 0;
                for (int dir : {-1, 1}) {
                    for (int k = 1; k < 64 && x + dir * k >= 0 && x + dir * k < kColumns; ++k) {
                        if (const float r = road(z, x + dir * k); r > 0) {
                            sum += r;
                            ++hits;
                            break;
                        }
                    }
                }
                y = sum / hits;
            }
            m.pos[i * 3] = x * 0.56f;
            m.pos[i * 3 + 1] = y;
            m.pos[i * 3 + 2] = z * 0.56f;
            m.points[i].height = y;
        }
    }
    return m;
}

// The engine's index list of one level of detail (every step-th vertex, the last cell takes what is left).
void EngineIndices(int rows, int columns, uint16_t* out, uint32_t* count, uint32_t step) {
    const int s = (int)step;
    const int nz = s > 1 ? std::max(rows / s, 1) : rows - 1, nx = s > 1 ? std::max(columns / s, 1) : columns - 1;
    for (int z = 0; z < nz; ++z) {
        const int dz = s > 1 && z == nz - 1 ? rows - z * s - 1 : s;
        for (int x = 0; x < nx; ++x) {
            const int dx = s > 1 && x == nx - 1 ? columns - x * s - 1 : s;
            const uint16_t a = (uint16_t)((x + columns * z) * s), b = (uint16_t)(a + dx), c = (uint16_t)(a + dz * columns),
                           d = (uint16_t)(c + dx);
            const uint16_t same[6] = {a, d, c, a, b, d}, other[6] = {a, b, c, c, b, d};
            memcpy(out + *count, (z & 1) == (x & 1) ? same : other, sizeof(same));
            *count += 6;
        }
    }
}

std::vector<uint16_t> Indices(uint32_t step) {
    std::vector<uint16_t> idx((size_t)(kRows - 1) * (kColumns - 1) * 6);
    uint32_t count = 0;
    EngineIndices(kRows, kColumns, idx.data(), &count, step);
    idx.resize(count);
    return idx;
}

// Every corner without data of a kept triangle is at most as high as the highest corner with data plus the climb of the
// road over the triangle's reach.
bool NothingAbove(const Mesh& m, const std::vector<float>& pos, const std::vector<uint16_t>& idx, size_t count) {
    for (size_t i = 0; i + 3 <= count; i += 3) {
        float road = -1e9f;
        for (int k = 0; k < 3; ++k)
            if (m.valid[idx[i + k]]) road = std::max(road, pos[idx[i + k] * 3 + 1]);
        for (int k = 0; k < 3; ++k)
            if (!m.valid[idx[i + k]] && pos[idx[i + k] * 3 + 1] > road + 7 * 0.05f + 1e-4f) return false;
    }
    return true;
}

bool OnlyFillDropped(const Mesh& m, const std::vector<uint16_t>& before, const std::vector<uint16_t>& after, size_t count) {
    size_t j = 0;
    for (size_t i = 0; i + 3 <= before.size(); i += 3) {
        if (!m.valid[before[i]] && !m.valid[before[i + 1]] && !m.valid[before[i + 2]]) continue;
        if (j + 3 > count || memcmp(&before[i], &after[j], 6)) return false;
        j += 3;
    }
    return j == count;
}

bool RoadKept(const Mesh& m, const std::vector<float>& pos) {
    for (size_t i = 0; i < m.valid.size(); ++i) {
        if (pos[i * 3] != m.pos[i * 3] || pos[i * 3 + 2] != m.pos[i * 3 + 2]) return false;
        if (m.valid[i] && pos[i * 3 + 1] != m.pos[i * 3 + 1]) return false;
    }
    return true;
}

void Direct() {
    printf("Made-up hill, direct calls\n");
    const Mesh m = Hill();
    std::vector<float> pos = m.pos;
    const size_t changed = ltmesh::LowerFill(pos.data(), m.valid.data(), kRows, kColumns, ltmesh::kRings);
    Check(changed > 0 && RoadKept(m, pos), "heights of vertices without data only");
    for (uint32_t step : {1u, 2u, 4u}) {
        const std::vector<uint16_t> before = Indices(step);
        std::vector<uint16_t> idx = before;
        const size_t count = ltmesh::DropFill(idx.data(), idx.size(), m.valid.data(), m.valid.size());
        char what[160];
        snprintf(what, sizeof(what), "step %u: %zu of %zu triangles kept, only those without data gone", step, count / 3,
                 before.size() / 3);
        Check(count < before.size() && OnlyFillDropped(m, before, idx, count), what);
        snprintf(what, sizeof(what), "step %u: the game's fill-in hangs above the road, the fixed one does not", step);
        Check(!NothingAbove(m, m.pos, idx, count) && NothingAbove(m, pos, idx, count), what);
    }
    const std::vector<uint8_t> none(m.valid.size(), 0);
    std::vector<uint16_t> idx = Indices(1);
    const size_t left = ltmesh::DropFill(idx.data(), idx.size(), none.data(), none.size());
    Check(left == 3 && !idx[0] && !idx[1] && !idx[2], "a section without any data keeps one triangle without area");
    idx = Indices(1);
    const std::vector<uint16_t> before = idx;
    Check(ltmesh::DropFill(idx.data(), idx.size(), none.data(), 10) == idx.size() && idx == before,
          "an index past the vertices: the list stays");
}

// ---------------------------------------------------------------- fake engine

struct Made {
    std::vector<uint16_t> idx[3];
    std::vector<float> pos, attributes;
    int buffers = 0;
    int updates = 0;
} g_made;
std::vector<std::unique_ptr<Made>> g_live;  // meshes made and not released
const Made* g_drawn = nullptr;
const Mesh* g_mesh = nullptr;
bool g_wrongHeights = false;

__declspec(noinline) void FakeIndices(int rows, int columns, uint16_t* indices, uint32_t* count, uint64_t, uint32_t step) {
    EngineIndices(rows, columns, indices, count, step);
}

__declspec(noinline) void* FakeCreateVb(void*, uint8_t* desc, void*) {
    int n = 0;
    const float* data = nullptr;
    memcpy(&n, desc + 0x20, sizeof(n));
    memcpy(&data, desc + 0x30, sizeof(data));
    if (g_made.buffers++ == 0) g_made.pos.assign(data, data + n * 3);
    else g_made.attributes.assign(data, data + n * 7);
    return desc;
}

void (*volatile g_callIndices)(int, int, uint16_t*, uint32_t*, uint64_t, uint32_t) = FakeIndices;
void* (*volatile g_callCreateVb)(void*, uint8_t*, void*) = FakeCreateVb;

__declspec(noinline) void* FakeCtor(uint8_t* self, void* track, void*, void*, void*, void*, void* allocator) {
    g_made = Made{};
    const Mesh& m = *g_mesh;
    const int n = kRows * kColumns;
    std::vector<const Point*> points((size_t)n);
    for (int i = 0; i < n; ++i) points[i] = m.valid[i] ? &m.points[i] : nullptr;
    const void* p = points.data();
    memcpy(self + 0x18, &n, sizeof(n));
    memcpy(self + 0x28, &p, sizeof(p));
    std::vector<float> pos = m.pos, attributes((size_t)n * 7, 0.5f);
    if (g_wrongHeights)
        for (int i = 0; i < n; ++i) pos[i * 3 + 1] += 1;
    for (int lod = 0; lod < 3; ++lod) {
        std::vector<uint16_t> idx((size_t)(kRows - 1) * (kColumns - 1) * 6);
        uint32_t count = 0;
        g_callIndices(kRows, kColumns, idx.data(), &count, 0, 1u << lod);
        idx.resize(count);
        g_made.idx[lod] = idx;
    }
    for (const std::vector<float>* v : {&pos, &attributes}) {
        uint8_t desc[0x40] = {};
        const float* data = v->data();
        memcpy(desc + 0x20, &n, sizeof(n));
        memcpy(desc + 0x30, &data, sizeof(data));
        g_callCreateVb(track, desc, allocator);
    }
    g_live.push_back(std::make_unique<Made>(std::move(g_made)));
    const Made* mesh = g_live.back().get();
    memcpy(self, &mesh, sizeof(mesh));
    return self;
}

Made* MeshOf(const uint8_t* self) {
    Made* m = nullptr;
    memcpy(&m, self, sizeof(m));
    return m;
}
__declspec(noinline) void FakeDraw(uint8_t* self, void*, void*, char) { g_drawn = MeshOf(self); }
__declspec(noinline) bool FakeUpdate(uint8_t* self, void* a, void* b) { return ++MeshOf(self)->updates > 0 && a == b; }
__declspec(noinline) void FakeRelease(uint8_t* self) {
    const Made* m = MeshOf(self);
    std::erase_if(g_live, [&](const auto& p) { return p.get() == m; });
    memset(self, 0, 8);
}
void* (*volatile g_callCtor)(uint8_t*, void*, void*, void*, void*, void*, void*) = FakeCtor;
void (*volatile g_callDraw)(uint8_t*, void*, void*, char) = FakeDraw;
bool (*volatile g_callUpdate)(uint8_t*, void*, void*) = FakeUpdate;
void (*volatile g_callRelease)(uint8_t*) = FakeRelease;

void Build() {
    g_live.clear();
    uint8_t self[0x40] = {};
    g_callCtor(self, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    if (!g_live.empty()) g_made = std::move(*g_live.front());
    g_live.clear();
}

void Switch(const Mesh& m, const std::vector<float>& fixed) {
    EditCfg([](Config& c) { c.testKey = VK_F7; c.liveTrackFix = false; });
    g_live.clear();
    uint8_t self[2][0x40] = {};
    for (uint8_t* s : self) g_callCtor(s, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    Check(g_live.size() == 4 && ltmesh::TestTwins() == 2, "test_key set: two sections have both meshes");
    bool ok = true;
    for (bool fix : {false, true, false, true}) {
        EditCfg([fix](Config& c) { c.liveTrackFix = fix; });
        for (uint8_t* s : self) {
            g_callDraw(s, nullptr, nullptr, 0);
            ok &= g_drawn && g_drawn->pos == (fix ? fixed : m.pos) &&
                  (g_drawn->idx[0].size() < Indices(1).size()) == fix;
        }
    }
    Check(ok, "live_track_fix switches the mesh that is drawn at once");
    g_callUpdate(self[0], nullptr, nullptr);
    int updated = 0;
    for (const auto& p : g_live) updated += p->updates;
    Check(updated == 2, "an update reaches both meshes of its section only");
    g_callRelease(self[0]);
    ok = g_live.size() == 2 && ltmesh::TestTwins() == 1;
    g_callDraw(self[1], nullptr, nullptr, 0);
    ok &= g_drawn && g_drawn->pos == fixed;
    g_callRelease(self[1]);
    Check(ok && g_live.empty() && ltmesh::TestTwins() == 0, "the release frees both meshes");
    EditCfg([](Config& c) { c.testKey = 0; c.liveTrackFix = true; });
}

void Hooked() {
    printf("Through the hooks, fake engine functions\n");
    const Mesh m = Hill();
    g_mesh = &m;
    if (!ltmesh::TestInstall((void*)FakeCtor, (void*)FakeIndices, (void*)FakeCreateVb, (void*)FakeDraw, (void*)FakeUpdate,
                             (void*)FakeRelease)) {
        Check(false, "hooks");
        return;
    }
    EditCfg([](Config& c) { c.testKey = 0; c.liveTrackFix = true; });
    Build();
    std::vector<float> expected = m.pos;
    ltmesh::LowerFill(expected.data(), m.valid.data(), kRows, kColumns, ltmesh::kRings);
    Check(g_made.buffers == 2 && g_made.pos == expected, "positions fixed before the buffer is made");
    Check(g_made.attributes == std::vector<float>(m.valid.size() * 7, 0.5f), "attributes as the game made them");
    bool ok = true;
    for (int lod = 0; lod < 3; ++lod) {
        const std::vector<uint16_t> before = Indices(1u << lod);
        ok &= g_made.idx[lod].size() < before.size() &&
              OnlyFillDropped(m, before, g_made.idx[lod], g_made.idx[lod].size());
    }
    Check(ok, "the three index lists without the triangles that have no data");

    EditCfg([](Config& c) { c.liveTrackFix = false; });
    Build();
    ok = g_made.pos == m.pos;
    for (int lod = 0; lod < 3; ++lod) ok &= g_made.idx[lod] == Indices(1u << lod);
    Check(ok, "live_track_fix=0: the section as the game makes it");

    uint32_t count = 0;
    std::vector<uint16_t> idx((size_t)(kRows - 1) * (kColumns - 1) * 6);
    EditCfg([](Config& c) { c.liveTrackFix = true; });
    g_callIndices(kRows, kColumns, idx.data(), &count, 0, 1);
    Check(count == idx.size() && idx == Indices(1), "a call outside a section passes through");

    Switch(m, expected);

    g_wrongHeights = true;
    Build();
    g_wrongHeights = false;
    std::vector<float> moved = m.pos;
    for (size_t i = 0; i < m.valid.size(); ++i) moved[i * 3 + 1] += 1;
    Check(g_made.pos == moved, "heights that are not the points': the positions stay (ERROR in the log is expected)");
    Build();
    ok = g_made.pos == m.pos;
    for (int lod = 0; lod < 3; ++lod) ok &= g_made.idx[lod] == Indices(1u << lod);
    Check(ok, "after that the fix is off for the session");
}

// ---------------------------------------------------------------- meshes from a capture

template <class T>
std::vector<T> Load(const fs::path& p) {
    std::vector<T> v;
    FILE* f = _wfopen(p.c_str(), L"rb");
    if (!f) return v;
    v.resize((size_t)(fs::file_size(p) / sizeof(T)));
    v.resize(fread(v.data(), sizeof(T), v.size(), f));
    fclose(f);
    return v;
}
template <class T>
bool Save(const fs::path& p, const std::vector<T>& v, size_t n) {
    FILE* f = _wfopen(p.c_str(), L"wb");
    if (!f) return false;
    const bool ok = fwrite(v.data(), sizeof(T), n, f) == n;
    return !fclose(f) && ok;
}

void Captured(const char* dir) {
    printf("Section meshes in %s\n", dir);
    size_t meshes = 0, skipped = 0, triangles = 0, kept = 0, vertices = 0, changed = 0;
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    double ms = 0;
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(dir)) {
        const std::string name = e.path().filename().string();
        if (name.size() > 8 && name.compare(name.size() - 8, 8, "_pos.bin") == 0) files.push_back(e.path());
    }
    bool ok = true;
    for (const fs::path& p : files) {
        std::string stem = p.string();
        stem.resize(stem.size() - 8);
        std::vector<float> pos = Load<float>(p), att = Load<float>(stem + "_att.bin");
        std::vector<uint16_t> idx = Load<uint16_t>(stem + "_idx.bin");
        const size_t n = pos.size() / 3;
        size_t columns = 1;
        while (columns < n && pos[columns * 3 + 2] == pos[2]) ++columns;
        if (n < 9 || n % columns || att.size() < n * 7 || idx.empty()) {
            ++skipped;
            continue;
        }
        // The values the game gives a vertex without data: 30 m from the racing line, no saturation.
        std::vector<uint8_t> valid(n);
        for (size_t i = 0; i < n; ++i) valid[i] = !(att[i * 7 + 4] == 30.0f && att[i * 7 + 5] == 0.0f);
        const std::vector<float> before = pos;
        QueryPerformanceCounter(&a);
        const size_t count = ltmesh::DropFill(idx.data(), idx.size(), valid.data(), n);
        changed += ltmesh::LowerFill(pos.data(), valid.data(), (int)(n / columns), (int)columns, ltmesh::kRings);
        QueryPerformanceCounter(&b);
        ms += 1000.0 * (double)(b.QuadPart - a.QuadPart) / (double)f.QuadPart;
        for (size_t i = 0; i < n; ++i) ok &= !valid[i] || before[i * 3 + 1] == pos[i * 3 + 1];
        ++meshes;
        triangles += idx.size() / 3;
        kept += count / 3;
        vertices += n;
        ok &= Save(stem + "_pos_fixed.bin", pos, pos.size()) && Save(stem + "_idx_fixed.bin", idx, count);
    }
    printf("  %zu meshes (%zu skipped): %zu of %zu triangles kept, %zu of %zu heights changed, %.2f ms\n", meshes, skipped,
           kept, triangles, changed, vertices, ms);
    Check(ok && meshes > 0, "track heights as they were, results saved");
}

}  // namespace

int RunLiveTrackMesh(const char* dir) {
    Direct();
    Hooked();
    if (dir) Captured(dir);
    printf("%s\n", g_bad ? "FAILED" : "PASS");
    return g_bad ? 1 : 0;
}
