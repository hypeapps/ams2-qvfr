#include "live_track_mesh.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <exception>
#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common.h"
#include "hooks.h"

namespace qvfr::ltmesh {

namespace {

using hooks::Id;
using hooks::Module;

// LiveTrackSectionMesh: vertex count and, per vertex, its live track point (null: no data).
constexpr size_t kSectionVertices = 0x18;
constexpr size_t kSectionPoints = 0x28;
constexpr size_t kPointHeight = 0xc;
constexpr size_t kSectionSize = 0x38;
// Engine vertex buffer description.
constexpr size_t kDescCount = 0x20;
constexpr size_t kDescData = 0x30;
constexpr int kMaxSide = 4096;

using SectionCtorFn = void* (*)(uint8_t* self, void* track, void* section, void* material, void* defaults, void* defaults2,
                                void* allocator);
using IndicesFn = void (*)(int rows, int columns, uint16_t* indices, uint32_t* count, uint64_t unused, uint32_t step);
using CreateVbFn = void* (*)(void* device, uint8_t* desc, void* allocator);
using DrawFn = void (*)(uint8_t* self, void* context, void* unused, char lowest);
using UpdateFn = bool (*)(uint8_t* self, void* defaults, void* defaults2);
using ReleaseFn = void (*)(uint8_t* self);
SectionCtorFn o_sectionCtor = nullptr;
IndicesFn o_indices = nullptr;
CreateVbFn o_createVb = nullptr;
DrawFn o_draw = nullptr;
UpdateFn o_update = nullptr;
ReleaseFn o_release = nullptr;

// The section this thread is making: the ctor makes the index lists first, then the positions, then the attributes.
struct Section {
    uint8_t* self = nullptr;
    int rows = 0, columns = 0;
    bool checked = false, usable = false, positionsDone = false;
    std::vector<uint8_t> valid;
    std::vector<float> height;  // of the vertices with data
    std::vector<float> pos;
};
thread_local Section* t_section = nullptr;

std::atomic<bool> g_off{false};  // the engine's data is not what this code expects
std::atomic<uint64_t> g_sections{0}, g_asGame{0}, g_triangles{0}, g_dropped{0}, g_vertices{0}, g_heights{0};
std::atomic<uint64_t> g_us{0};

// Testers: the mesh as the game has it of each fixed section, by the section.
struct alignas(16) Twin {
    uint8_t bytes[(kSectionSize + 15) & ~(size_t)15] = {};
};
bool g_testHooks = false;  // draw, update and release are hooked
std::shared_mutex g_twinsM;
std::unordered_map<const uint8_t*, std::unique_ptr<Twin>> g_twins;

uint64_t g_logged = 0;  // sections at the last stats line (render thread)

void TurnOff(const char* why) {
    if (g_off.exchange(true)) return;
    Log("ERROR: Live track meshes: %s; the game's meshes stay as they are", why);
}

bool TryWrite(void* p, const void* from, size_t n) {
    __try {
        memcpy(p, from, n);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                  : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

// Reads which vertices have data. Once per section, at its first index list.
bool ReadPoints(Section& s, int rows, int columns) {
    if (s.checked) return s.usable && rows == s.rows && columns == s.columns;
    s.checked = true;
    int n = 0;
    uint8_t* points = nullptr;
    if (rows < 2 || columns < 2 || rows > kMaxSide || columns > kMaxSide ||
        !hooks::TryRead(s.self + kSectionVertices, &n, sizeof(n)) || n != rows * columns ||
        !hooks::TryRead(s.self + kSectionPoints, &points, sizeof(points)) || !points) {
        TurnOff("a section has another layout");
        return false;
    }
    if (n > 0x10000) return false;  // more than 16-bit indices reach; this section stays as it is
    std::vector<uint8_t*> p((size_t)n);
    if (!hooks::TryRead(points, p.data(), p.size() * sizeof(p[0]))) {
        TurnOff("a section's points are not readable");
        return false;
    }
    s.valid.assign((size_t)n, 0);
    s.height.assign((size_t)n, 0.0f);
    for (size_t i = 0; i < p.size(); ++i) {
        if (!p[i]) continue;
        if (!hooks::TryRead(p[i] + kPointHeight, &s.height[i], sizeof(float)) || !std::isfinite(s.height[i])) {
            TurnOff("a live track point has another layout");
            return false;
        }
        s.valid[i] = 1;
    }
    s.rows = rows;
    s.columns = columns;
    return s.usable = true;
}

void FixIndices(Section& s, int rows, int columns, uint16_t* indices, uint32_t* count) {
    if (!indices || !count || *count < 3 || !ReadPoints(s, rows, columns)) return;
    const size_t left = DropFill(indices, *count, s.valid.data(), s.valid.size());
    g_triangles += *count / 3;
    g_dropped += (*count - left) / 3;
    *count = (uint32_t)left;
}

// The positions are the ctor's own array, which the engine copies into the buffer after this.
void FixPositions(Section& s, uint8_t* desc) {
    if (s.positionsDone || !s.usable) return;
    s.positionsDone = true;
    int n = 0;
    uint8_t* data = nullptr;
    const size_t count = s.valid.size();
    s.pos.resize(count * 3);
    if (!hooks::TryRead(desc + kDescCount, &n, sizeof(n)) || (size_t)n != count ||
        !hooks::TryRead(desc + kDescData, &data, sizeof(data)) || !data ||
        !hooks::TryRead(data, s.pos.data(), s.pos.size() * sizeof(float))) {
        TurnOff("a section's positions have another layout");
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        if (s.valid[i] && s.pos[i * 3 + 1] != s.height[i]) {
            TurnOff("a section's heights are not its points' heights");
            return;
        }
    }
    const size_t changed = LowerFill(s.pos.data(), s.valid.data(), s.rows, s.columns, kRings);
    if (changed && !TryWrite(data, s.pos.data(), s.pos.size() * sizeof(float))) {
        TurnOff("a section's positions are not writable");
        return;
    }
    g_vertices += count;
    g_heights += changed;
}

template <class F>
void Protect(const char* what, F&& f) {
    try {
        f();
    } catch (const std::exception& e) {
        TurnOff(e.what());
    } catch (...) {
        TurnOff(what);
    }
}

uint64_t NowUs() {
    static const uint64_t freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return (uint64_t)f.QuadPart;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)t.QuadPart * 1000000 / freq;
}

uint8_t* TwinOf(const uint8_t* self) {
    std::shared_lock lock(g_twinsM);
    auto it = g_twins.find(self);
    return it == g_twins.end() ? nullptr : it->second->bytes;
}

std::unique_ptr<Twin> TakeTwin(const uint8_t* self) {
    std::unique_lock lock(g_twinsM);
    auto it = g_twins.find(self);
    if (it == g_twins.end()) return nullptr;
    std::unique_ptr<Twin> t = std::move(it->second);
    g_twins.erase(it);
    return t;
}

bool HasMesh(const uint8_t* section) {
    void* primitive = nullptr;
    memcpy(&primitive, section, sizeof(primitive));
    return primitive != nullptr;
}

void D_Draw(uint8_t* self, void* context, void* unused, char lowest) {
    if (!Cfg().liveTrackFix)
        if (uint8_t* twin = TwinOf(self)) self = twin;
    o_draw(self, context, unused, lowest);
}

bool D_Update(uint8_t* self, void* defaults, void* defaults2) {
    if (uint8_t* twin = TwinOf(self)) o_update(twin, defaults, defaults2);
    return o_update(self, defaults, defaults2);
}

void D_Release(uint8_t* self) {
    if (std::unique_ptr<Twin> t = TakeTwin(self)) o_release(t->bytes);
    o_release(self);
}

void* D_SectionCtor(uint8_t* self, void* track, void* section, void* material, void* defaults, void* defaults2,
                    void* allocator) {
    const bool both = g_testHooks && Cfg().testKey != 0;
    const bool fix = !g_off && (Cfg().liveTrackFix || both);
    ++(fix ? g_sections : g_asGame);
    if (!fix) return o_sectionCtor(self, track, section, material, defaults, defaults2, allocator);
    Section s;
    s.self = self;
    t_section = &s;
    void* r = o_sectionCtor(self, track, section, material, defaults, defaults2, allocator);
    t_section = nullptr;
    if (both && !g_off && s.usable && HasMesh(self)) {
        Protect("second mesh", [&] {
            auto twin = std::make_unique<Twin>();
            o_sectionCtor(twin->bytes, track, section, material, defaults, defaults2, allocator);
            if (!HasMesh(twin->bytes)) {
                o_release(twin->bytes);
                return;
            }
            std::unique_lock lock(g_twinsM);
            g_twins[self] = std::move(twin);
        });
    }
    return r;
}

void D_Indices(int rows, int columns, uint16_t* indices, uint32_t* count, uint64_t unused, uint32_t step) {
    o_indices(rows, columns, indices, count, unused, step);
    Section* s = t_section;
    if (!s || g_off) return;
    const uint64_t t0 = NowUs();
    Protect("index list", [&] { FixIndices(*s, rows, columns, indices, count); });
    g_us += NowUs() - t0;
}

void* D_CreateVb(void* device, uint8_t* desc, void* allocator) {
    if (Section* s = t_section; s && !g_off) {
        const uint64_t t0 = NowUs();
        Protect("positions", [&] { FixPositions(*s, desc); });
        g_us += NowUs() - t0;
    }
    return o_createVb(device, desc, allocator);
}

// The ctor last: until it runs through the detour the other two only pass the call on.
bool InstallAt(void* ctor, void* indices, void* createVb) {
    return hooks::CreateAt(indices, (void*)D_Indices, (void**)&o_indices, "LtSectionIndices") &&
           hooks::CreateAt(createVb, (void*)D_CreateVb, (void**)&o_createVb, "CreateVertexBuffer") &&
           hooks::CreateAt(ctor, (void*)D_SectionCtor, (void**)&o_sectionCtor, "LtSectionCtor");
}

bool InstallTestAt(void* draw, void* update, void* release) {
    return g_testHooks = hooks::CreateAt(release, (void*)D_Release, (void**)&o_release, "LtSectionRelease") &&
                         hooks::CreateAt(update, (void*)D_Update, (void**)&o_update, "LtSectionUpdate") &&
                         hooks::CreateAt(draw, (void*)D_Draw, (void**)&o_draw, "LtSectionDraw");
}

}  // namespace

size_t DropFill(uint16_t* indices, size_t count, const uint8_t* valid, size_t vertices) {
    for (size_t i = 0; i < count; ++i)
        if (indices[i] >= vertices) return count;
    size_t out = 0;
    for (size_t i = 0; i + 3 <= count; i += 3) {
        const uint16_t a = indices[i], b = indices[i + 1], c = indices[i + 2];
        if (!valid[a] && !valid[b] && !valid[c]) continue;
        indices[out++] = a;
        indices[out++] = b;
        indices[out++] = c;
    }
    if (!out && count >= 3) {
        indices[0] = indices[1] = indices[2] = 0;
        out = 3;
    }
    return out;
}

size_t LowerFill(float* pos, const uint8_t* valid, int rows, int columns, int rings) {
    const size_t n = (size_t)rows * columns;
    std::vector<uint8_t> done(valid, valid + n);
    std::vector<std::pair<size_t, float>> ring;
    size_t changed = 0;
    for (int k = 0; k < rings; ++k) {
        ring.clear();
        for (int z = 0; z < rows; ++z) {
            for (int x = 0; x < columns; ++x) {
                const size_t i = (size_t)z * columns + x;
                if (done[i]) continue;
                float low = 0;
                bool any = false;
                for (int nz = std::max(z - 1, 0); nz <= std::min(z + 1, rows - 1); ++nz) {
                    for (int nx = std::max(x - 1, 0); nx <= std::min(x + 1, columns - 1); ++nx) {
                        const size_t j = (size_t)nz * columns + nx;
                        if (!done[j]) continue;
                        low = any ? std::min(low, pos[j * 3 + 1]) : pos[j * 3 + 1];
                        any = true;
                    }
                }
                if (any) ring.push_back({i, low});
            }
        }
        if (ring.empty()) break;
        for (const auto& [i, y] : ring) {
            changed += pos[i * 3 + 1] != y;
            pos[i * 3 + 1] = y;
            done[i] = 1;
        }
    }
    return changed;
}

void Install() {
    static bool first = true;
    if (!first) return;
    first = false;
    if (!hooks::Init()) return;
    if (!hooks::Ready(Module::LiveTrackMesh)) {
        Log("Live track meshes: not fixed on this game build (%s)", hooks::Lacks(Module::LiveTrackMesh).c_str());
        return;
    }
    const bool ok = InstallAt((void*)hooks::Address(Id::LtSectionCtor), (void*)hooks::Address(Id::LtSectionIndices),
                              (void*)hooks::Address(Id::CreateVertexBuffer));
    Log("Live track meshes: hooks %s (live_track_fix %s)", ok ? "installed" : "FAILED", Cfg().liveTrackFix ? "on" : "off");
    if (!ok || !Cfg().testKey) return;
    if (!hooks::Ready(Module::LiveTrackTest))
        Log("Live track meshes: no switch while driving on this game build (%s)",
            hooks::Lacks(Module::LiveTrackTest).c_str());
    else
        Log("Live track meshes: switch while driving (test_key) %s: each section is made fixed and as the game has it",
            InstallTestAt((void*)hooks::Address(Id::LtSectionDraw), (void*)hooks::Address(Id::LtSectionUpdate),
                          (void*)hooks::Address(Id::LtSectionRelease))
                ? "ready"
                : "FAILED");
}

bool TestInstall(void* sectionCtor, void* indices, void* createVertexBuffer, void* draw, void* update, void* release) {
    return hooks::Init() && InstallTestAt(draw, update, release) && InstallAt(sectionCtor, indices, createVertexBuffer);
}

size_t TestTwins() {
    std::shared_lock lock(g_twinsM);
    return g_twins.size();
}

void LogStats() {
    const uint64_t sections = g_sections + g_asGame;
    if (sections == g_logged) return;
    g_logged = sections;
    Log("Live track meshes (live_track_fix %s%s): sections made so far %llu fixed, %llu as the game has them; triangles "
        "without data dropped %llu of %llu, heights next to the track lowered %llu of %llu vertices, %.1f ms in all; %zu "
        "sections with both meshes for the switch while driving",
        Cfg().liveTrackFix ? "on" : "off", g_off ? ", STOPPED" : "", (unsigned long long)g_sections.load(),
        (unsigned long long)g_asGame.load(), (unsigned long long)g_dropped.load(), (unsigned long long)g_triangles.load(),
        (unsigned long long)g_heights.load(), (unsigned long long)g_vertices.load(), g_us.load() / 1000.0, TestTwins());
}

}  // namespace qvfr::ltmesh
