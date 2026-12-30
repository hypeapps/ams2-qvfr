#include "four_views.h"

#include <wrl/client.h>

#include <nvapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>

#include "common.h"
#include "constant_reads.h"
#include "four_views_rows_cs.h"  // kFourViewsRowsCS
#include "four_views_sun_cs.h"   // kFourViewsSunCS (fxc from shaders/four_views.hlsl)
#include "hook_prof.h"
#include "mvr_ps.h"
#include "mvr_ps_patch.h"
#include "mvr_vs.h"

namespace qvfr::fourviews {

namespace {

using Microsoft::WRL::ComPtr;

static_assert(kTextures == mvrps::kTextures + 1 && kBonnet == mvrps::kTextures);
static_assert(kPsRows == dxbc::kMvrPsEyesRows);
static_assert(kViews == dxbc::kEyeViews);
static_assert(dxbc::MvrVsPatchOptions{.extraViews = kViews - 1}.PairRow(0) == kVsPairRow && dxbc::MvrVsPatchOptions{.extraViews = kViews - 1}.PairRow(3) == kVsRows);

// The ways to draw four views: an instance per view, an instance per eye with Multi-View Rendering, that in the corner layout
// (vertex shaders; the pixel shaders are WayPairs').
enum Way { WayFour, WayPairs, WayPairsCorner, kWays };

dxbc::MvrVsPatchOptions VsOptions(Way way = WayFour) {
    dxbc::MvrVsPatchOptions o;
    o.api = dxbc::MvrApi::Instanced;
    o.cbSlot = mvrvs::kCbSlot;
    o.extraViews = kViews - 1;
    o.eyes = true;
    o.pairs = way != WayFour;
    o.view0 = way == WayPairsCorner;
    return o;
}
dxbc::MvrPsPatchOptions PsOptions(Way way) {
    dxbc::MvrPsPatchOptions o;
    o.cbSlot = mvrps::kCbSlot;
    o.texBase = mvrps::kTexBase;
    o.screenTextures.push_back(mvrps::kLiveTrackName);
    o.screenTextures.push_back("motionBlurMap_tex");
    o.unscaled = 1u << kBonnet;
    o.viewInput = way == WayFour;
    o.pairs = way != WayFour;
    o.eyes = true;
    return o;
}

std::atomic<const char*> g_faultWhy{nullptr};

template <class F>
bool Guard(const char* where, F&& f) {
    unsigned long code = 0;
    __try {
        f();
        return true;
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        if (!g_faultWhy.exchange("an exception in the four views' module"))
            Log("MVR four views: ERROR: exception 0x%08lX in %s; off until the setting goes on again", code, where);
        return false;
    }
}

// ---------------------------------------------------------------- shaders

struct Patch {
    std::string whyText;
    std::atomic<bool> done{false};  // `made` is complete
    Shader made;                    // the worker's result
    Shader seen;                    // the render thread's: Pending until done
    bool queued = false;            // render thread
    bool ahead = false;             // render thread: queued by MakeAhead, no draw has asked for it
    std::atomic<bool> taken{false};  // the worker has begun it
    ComPtr<ID3D11DeviceChild> shader;
};
struct Code {
    std::vector<uint8_t> bytes;
    bool pixel = false;
    char sum[40] = "";
    int camera = -1;  // render thread: ReadsCamera, -1 not looked yet
    Patch way[kWays];
};
struct LayoutCode {
    std::vector<D3D11_INPUT_ELEMENT_DESC> e;
    std::vector<std::string> names;
    std::vector<uint8_t> code;
    ComPtr<ID3D11InputLayout> twin[kViews + 1];
    bool failed[kViews + 1] = {};
};

std::shared_mutex g_m;  // the maps
std::unordered_map<std::string, std::unique_ptr<Code>> g_codes;  // by kind and checksum; never dropped
std::vector<Code*> g_all;  // of g_codes, in the order they came
std::unordered_map<void*, Code*> g_shaders;
std::unordered_map<void*, std::shared_ptr<LayoutCode>> g_layouts;
std::atomic<uint32_t> g_gen{1};
std::atomic<uint32_t> g_layoutCount{0};
std::atomic<uint32_t> g_layoutGen{0};
size_t g_bytes = 0;

struct Memo {
    void* shader = nullptr;
    uint32_t gen = 0;
    Code* code = nullptr;
};
constexpr unsigned kMemoBits = 11;
constexpr size_t kAheadPerFrame = 64;
Memo g_memo[2][size_t(1) << kMemoBits];
const Shader g_missing;

std::mutex g_workM;
struct Job {
    Code* code = nullptr;
    Way way = WayFour;
    ComPtr<ID3D11Device> dev;
};
std::deque<Job> g_work;   // asked for by a draw: made first
std::deque<Job> g_ahead;  // MakeAhead's
bool g_working = false;
size_t g_aheadAt = 0;     // render thread: the next of g_all to queue
unsigned g_aheadWays = 0;  // render thread: the ways it is for
bool g_aheadOn = true;
std::atomic<uint32_t> g_aheadMade{0};
std::atomic<uint64_t> g_made[2] = {}, g_refused[2] = {}, g_plain{0}, g_makeUs{0};
bool g_sync = false;
std::atomic<bool> g_testMakeFault{false};
bool g_pairsToo = false, g_pairsCorner = false;  // render thread: MakePairsToo
thread_local bool t_making = false;

void Note(void* shader, const void* code, size_t len, bool pixel) {
    if (!shader || !code || len < 32) return;
    uint32_t s[4];
    memcpy(s, (const uint8_t*)code + 4, sizeof(s));
    char key[48];
    snprintf(key, sizeof(key), "%c%08x-%08x-%08x-%08x", pixel ? 'p' : 'v', s[0], s[1], s[2], s[3]);
    std::unique_lock lock(g_m);
    std::unique_ptr<Code>& c = g_codes[key];
    if (!c) {
        c = std::make_unique<Code>();
        c->bytes.assign((const uint8_t*)code, (const uint8_t*)code + len);
        c->pixel = pixel;
        snprintf(c->sum, sizeof(c->sum), "%s", key + 1);
        g_bytes += len;
        g_all.push_back(c.get());
    }
    g_shaders[shader] = c.get();
    g_gen.fetch_add(1, std::memory_order_acq_rel);
}

Code* Find(void* shader, bool pixel) {
    Memo& m = g_memo[pixel][hookprof::MemoSlot(shader, kMemoBits)];
    const uint32_t gen = g_gen.load(std::memory_order_acquire);
    if (m.shader == shader && m.gen == gen) return m.code;
    Code* c = nullptr;
    {
        std::shared_lock lock(g_m);
        if (auto it = g_shaders.find(shader); it != g_shaders.end() && it->second->pixel == pixel) c = it->second;
    }
    m = {shader, gen, c};
    return c;
}

// What the shader reads of the eye besides the patch's result.
void Classify(const Code& c, Shader& s) {
    std::vector<dxbc::ConstantRead> reads;
    if (!dxbc::ReadConstants(c.bytes.data(), c.bytes.size(), reads)) return;
    static const char* const kEye[] = {"view", "viewI", "projMatrix", "viewProj", "viewProjI", "worldCameraPos",
                                       "worldViewProj", "worldView"};
    bool eye = false, suns = false, sunOk = true;
    for (const dxbc::ConstantRead& r : reads) {
        if (r.slot == kCameraSlot) s.camera = true;
        if (r.name.empty()) eye = true;
        if (r.name == "sunScreenPos") {
            const uint32_t at = r.at / 16 * 16;  // the variable starts its register
            sunOk = sunOk && !r.indexed && r.slot < 14 && at + 16 <= 1024 && (!suns || (s.sunSlot == r.slot && s.sunAt == at / 4));
            s.sunSlot = (uint8_t)r.slot;
            s.sunAt = (uint16_t)(at / 4);
            suns = true;
            continue;
        }
        for (const char* n : kEye) eye = eye || r.name == n;
        for (const std::string& n : dxbc::kEyeRefusedConstants) eye = eye || r.name == n;
    }
    if (suns)  // the window copied for the right eye holds 64 constants
        for (const dxbc::ConstantRead& r : reads) sunOk = sunOk && (r.slot != s.sunSlot || r.at + r.bytes <= 1024);
    s.eyeFree = !eye && !suns;
    s.sun = suns && sunOk && !eye;
}

// A vertex shader with the custom semantics of Multi-View Rendering.
HRESULT CreatePairVs(ID3D11Device* dev, const std::vector<uint8_t>& code, ID3D11VertexShader** out) {
    NV_CUSTOM_SEMANTIC sem[2] = {};
    for (NV_CUSTOM_SEMANTIC& s : sem) s.version = NV_CUSTOM_SEMANTIC_VERSION;
    sem[0].NVCustomSemanticType = NV_POSITION_SEMANTIC;
    strcpy_s(sem[0].NVCustomSemanticNameString, "NV_POSITION");
    sem[1].NVCustomSemanticType = NV_CLIP_DISTANCE_0_SEMANTIC;
    strcpy_s(sem[1].NVCustomSemanticNameString, "NV_CLIP_DISTANCE_0");
    NvAPI_D3D11_CREATE_VERTEX_SHADER_EX args = {};
    args.version = NVAPI_D3D11_CREATEVERTEXSHADEREX_VERSION;
    args.NumCustomSemantics = 2;
    args.pCustomSemantics = sem;
    return NvAPI_D3D11_CreateVertexShaderEx(dev, code.data(), code.size(), nullptr, &args, out) == NVAPI_OK ? S_OK : E_FAIL;
}

void Make(Code& c, Way way, ID3D11Device* dev) {
    Patch& t = c.way[way];
    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    if (g_testMakeFault.exchange(false, std::memory_order_relaxed)) *(volatile int*)nullptr = 0;
    Shader s;
    s.sum = c.sum;
    std::vector<uint8_t> out;
    std::string err;
    bool patched = false;
    if (c.pixel) {
        dxbc::MvrPsPatchInfo info;
        const dxbc::MvrPsPatchResult r = dxbc::PatchPsForMvr(c.bytes.data(), c.bytes.size(), PsOptions(way), out, &info, &err);
        patched = r == dxbc::MvrPsPatchResult::Patched;
        if (r == dxbc::MvrPsPatchResult::NotNeeded) s.state = State::NotNeeded;
        for (size_t k = 0; k < kTextures && k < info.textureRegs.size(); ++k)
            if (info.textureRegs[k] < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT) {
                s.slot[k] = (uint8_t)info.textureRegs[k];
                s.slotMask |= uint8_t(1u << k);
            }
    } else {
        patched = dxbc::PatchVsForMvr(c.bytes.data(), c.bytes.size(), VsOptions(way), out, nullptr, &err);
    }
    Classify(c, s);
    if (patched) {
        t_making = true;
        HRESULT hr;
        if (c.pixel) {
            ID3D11PixelShader* ps = nullptr;
            hr = dev->CreatePixelShader(out.data(), out.size(), nullptr, &ps);
            t.shader.Attach(ps);
        } else {
            ID3D11VertexShader* vs = nullptr;
            hr = way != WayFour ? CreatePairVs(dev, out, &vs) : dev->CreateVertexShader(out.data(), out.size(), nullptr, &vs);
            t.shader.Attach(vs);
        }
        t_making = false;
        if (SUCCEEDED(hr) && t.shader) {
            s.state = State::Ready;
            s.patched = t.shader.Get();
        } else {
            char b[64];
            snprintf(b, sizeof(b), "the patched shader could not be made (0x%08lX)", (unsigned long)hr);
            err = b;
        }
    }
    if (s.state == State::Missing) {
        if (const size_t at = err.find(" at token"); at != std::string::npos) err.resize(at);
        t.whyText = err;
        s.state = State::Refused;
        s.why = t.whyText.c_str();
        if (way == WayFour) g_refused[c.pixel].fetch_add(1, std::memory_order_relaxed);
    } else if (way == WayFour) {
        (s.state == State::NotNeeded ? g_plain : g_made[c.pixel]).fetch_add(1, std::memory_order_relaxed);
    }
    t.made = s;
    QueryPerformanceCounter(&t1);
    g_makeUs.fetch_add((uint64_t)((t1.QuadPart - t0.QuadPart) * 1000000 / freq.QuadPart), std::memory_order_relaxed);
    t.done.store(true, std::memory_order_release);
}

void Work() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        Job job;
        {
            std::lock_guard lock(g_workM);
            std::deque<Job>& from = g_work.empty() ? g_ahead : g_work;
            if (from.empty()) {
                g_working = false;
                return;
            }
            job = std::move(from.front());
            from.pop_front();
            if (job.code->way[job.way].taken.exchange(true)) continue;  // asked for by a draw while it waited in g_ahead
            if (&from == &g_ahead) g_aheadMade.fetch_add(1, std::memory_order_relaxed);
        }
        if (Guard("a patched shader", [&] { Make(*job.code, job.way, job.dev.Get()); })) continue;
        // This shader is refused and the others are still made: one left Pending would keep the four views off for good.
        t_making = false;
        Patch& t = job.code->way[job.way];
        t.made = Shader{};
        t.made.state = State::Refused;
        t.made.sum = job.code->sum;
        t.made.why = "an exception while its patch was made";
        t.done.store(true, std::memory_order_release);
    }
}

// The way of a shader for an instance per eye (MakePairsToo).
Way PairsWay(bool pixel) { return g_pairsCorner && !pixel ? WayPairsCorner : WayPairs; }

void Queue(Code* code, Way way, ID3D11Device* dev, bool ahead = false) {
    Patch& t = code->way[way];
    t.queued = true;
    t.ahead = ahead;
    t.seen.state = State::Pending;
    t.seen.sum = code->sum;
    if (g_sync) {
        Make(*code, way, dev);
        t.seen = t.made;
        return;
    }
    std::lock_guard lock(g_workM);
    (ahead ? g_ahead : g_work).push_back({code, way, dev});
    if (!g_working) {
        g_working = true;
        std::thread(Work).detach();
    }
}

// A draw asks for one that waits in g_ahead.
void Hurry(Code* code, Way way, ID3D11Device* dev) {
    Patch& t = code->way[way];
    if (!t.ahead) return;
    t.ahead = false;
    std::lock_guard lock(g_workM);
    if (!t.taken.load() && g_working) g_work.push_back({code, way, dev});  // it is still in g_ahead, so the worker runs
}

const Shader& GetCode(Code* code, bool pixel, ID3D11Device* dev, Way way) {
    Patch* const c = &code->way[way];
    if (c->seen.state != State::Missing && c->seen.state != State::Pending) return c->seen;
    if (c->queued) {
        if (c->done.load(std::memory_order_acquire)) {
            c->seen = c->made;
        } else if (c->ahead) {
            if (way == WayFour && g_pairsToo) Hurry(code, PairsWay(pixel), dev);
            Hurry(code, way, dev);
        }
        return c->seen;
    }
    const Way pairs = PairsWay(pixel);
    if (way == WayFour && g_pairsToo && !code->way[pairs].queued) Queue(code, pairs, dev);  // the worker goes in order
    Queue(code, way, dev);
    return c->seen;
}

const Shader& Get(void* shader, bool pixel, ID3D11Device* dev, Way way = WayFour) {
    Code* code = shader ? Find(shader, pixel) : nullptr;
    if (!code) return g_missing;
    return GetCode(code, pixel, dev, way);
}

// ---------------------------------------------------------------- constants

constexpr UINT kSunRows = 64;
struct FrameCb {
    float e[3][4], projL[4], projR[4];
    uint32_t sun[4];
    float vs[kVsRows][4], ps[kPsRows][4];
};
struct Window {
    ID3D11Buffer* b = nullptr;  // only compared
    UINT first = 0, num = 0;
    int set = 0;  // -1: free
    bool operator==(const Window& o) const { return b == o.b && first == o.first && num == o.num && set == o.set; }
};
struct Gpu {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11ComputeShader> rows, sun;
    ComPtr<ID3D11Buffer> frame, vsWork, psWork, sunWork, vsCb[kMaxWindows], psCb[kMaxWindows], sunCb[2], base[2][2];
    ComPtr<ID3D11UnorderedAccessView> vsUav, psUav, sunUav;
    bool failed = false;
};
Gpu g_g;
Eyes g_eyes;
double g_e[3][3] = {}, g_t[3] = {};
Window g_windows[kMaxWindows];
int g_windowN = 0;
FrameCb g_frameCb[2];  // by set of rows
int g_frameIn = -1;    // the set in the buffer

using D3 = double[3][3];
// E = view_L^-1 * view_R of two rigid views. False: a view is none.
bool Between(const float l[16], const float r[16], D3 e, double t[3]) {
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            double d = 0;
            for (int k = 0; k < 3; ++k) d += (double)l[4 * i + k] * l[4 * j + k];
            if (std::fabs(d - (i == j)) > 1e-3) return false;  // also not a number
        }
    double off = 0;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            e[i][j] = 0;
            for (int k = 0; k < 3; ++k) e[i][j] += (double)l[4 * k + i] * r[4 * k + j];
            off = std::max(off, std::fabs(e[i][j] - (i == j)));
        }
    if (!(off < 0.5)) return false;
    if (off < 2e-6)  // displays side by side: the rounding of the views goes
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) e[i][j] = i == j;
    for (int j = 0; j < 3; ++j) t[j] = r[12 + j] - (l[12] * e[0][j] + l[13] * e[1][j] + l[14] * e[2][j]);
    return std::isfinite(t[0] + t[1] + t[2]);
}

bool Ensure(ID3D11DeviceContext* c) {
    if (g_g.dev) return true;
    if (g_g.failed) return false;
    Gpu& g = g_g;
    c->GetDevice(&g.dev);
    HRESULT hr = g.dev->CreateComputeShader(kFourViewsRowsCS, sizeof(kFourViewsRowsCS), nullptr, &g.rows);
    if (SUCCEEDED(hr)) hr = g.dev->CreateComputeShader(kFourViewsSunCS, sizeof(kFourViewsSunCS), nullptr, &g.sun);
    auto cb = [&](UINT rows, ComPtr<ID3D11Buffer>& b) {
        const CD3D11_BUFFER_DESC d(rows * 16, D3D11_BIND_CONSTANT_BUFFER);
        if (SUCCEEDED(hr)) hr = g.dev->CreateBuffer(&d, nullptr, &b);
    };
    auto work = [&](UINT rows, ComPtr<ID3D11Buffer>& b, ComPtr<ID3D11UnorderedAccessView>& v) {
        CD3D11_BUFFER_DESC d(rows * 16, D3D11_BIND_UNORDERED_ACCESS);
        d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        if (SUCCEEDED(hr)) hr = g.dev->CreateBuffer(&d, nullptr, &b);
        D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R32_TYPELESS;
        u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        u.Buffer = {0, rows * 4, D3D11_BUFFER_UAV_FLAG_RAW};
        if (SUCCEEDED(hr)) hr = g.dev->CreateUnorderedAccessView(b.Get(), &u, &v);
    };
    cb(sizeof(FrameCb) / 16, g.frame);
    for (auto& b : g.vsCb) cb(kVsRows, b);
    for (auto& b : g.psCb) cb(kPsRows, b);
    for (auto& b : g.sunCb) cb(kSunRows, b);
    for (auto& b : g.base) {
        cb(kVsRows, b[0]);
        cb(kPsRows, b[1]);
    }
    work(kVsRows, g.vsWork, g.vsUav);
    work(kPsRows, g.psWork, g.psUav);
    work(kSunRows, g.sunWork, g.sunUav);
    if (SUCCEEDED(hr)) return true;
    Log("MVR four views: ERROR: the module's D3D11 objects could not be made (0x%08lX)", (unsigned long)hr);
    g = Gpu{};
    g.failed = true;
    return false;
}

// One dispatch over a window of the game's constants, the compute state as before after it.
void Dispatch(ID3D11DeviceContext1* c, ID3D11ComputeShader* cs, ID3D11Buffer* window, UINT first, UINT num,
              ID3D11UnorderedAccessView* u0, ID3D11UnorderedAccessView* u1) {
    ID3D11ComputeShader* was = nullptr;
    ID3D11Buffer* cbs[2] = {};
    UINT firsts[2] = {}, nums[2] = {};
    ID3D11UnorderedAccessView* uavs[2] = {};
    c->CSGetShader(&was, nullptr, nullptr);
    c->CSGetConstantBuffers1(0, 2, cbs, firsts, nums);
    c->CSGetUnorderedAccessViews(0, 2, uavs);
    c->CSSetShader(cs, nullptr, 0);
    if (num)
        c->CSSetConstantBuffers1(0, 1, &window, &first, &num);
    else
        c->CSSetConstantBuffers(0, 1, &window);
    ID3D11Buffer* frame = g_g.frame.Get();
    c->CSSetConstantBuffers(1, 1, &frame);
    ID3D11UnorderedAccessView* ours[2] = {u0, u1};
    c->CSSetUnorderedAccessViews(0, 2, ours, nullptr);
    c->Dispatch(1, 1, 1);
    c->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
    for (UINT i = 0; i < 2; ++i)
        if (cbs[i] && nums[i])
            c->CSSetConstantBuffers1(i, 1, &cbs[i], &firsts[i], &nums[i]);
        else
            c->CSSetConstantBuffers(i, 1, &cbs[i]);
    c->CSSetShader(was, nullptr, 0);
    if (was) was->Release();
    for (ID3D11Buffer* b : cbs)
        if (b) b->Release();
    for (ID3D11UnorderedAccessView* v : uavs)
        if (v) v->Release();
}

// ---------------------------------------------------------------- camera check

constexpr UINT kCameraBytes = 976;
constexpr int kChecks = 3;
constexpr uint64_t kCheckEvery = 150, kCheckRead = 3, kCheckLost = 120;  // frames
struct Check {
    ComPtr<ID3D11Buffer> staging[2];
    Eyes eyes;
    uint64_t frame = 0;  // 0: free
    bool have[2] = {};
};
Check g_checks[kChecks];
int g_checking = -1;  // the entry this frame fills
uint64_t g_frame = 0, g_checkNext = 0;
bool g_checkOk = false;
char g_checkWhy[200] = "the right eye's camera is not checked yet";
CheckState g_checkState;

void Compare(const float* l, const float* r, const Eyes& eyes) {
    float want[21][4];
    RightCamera(l, eyes, want);
    float rot = 0, move = 0, proj = 0;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            rot = std::max(rot, std::fabs(want[i][j] - r[4 * i + j]));
            rot = std::max(rot, std::fabs(want[4 + i][j] - r[16 + 4 * i + j]));
        }
    // The eye's place from viewI: a pass whose shaders read no worldCameraPos can leave that one unwritten.
    for (int j = 0; j < 3; ++j) move = std::max(move, std::fabs(want[7][j] - r[28 + j]));
    // Without the jitter: the two windows can be of targets of different sizes.
    constexpr int kJitter = 236;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            const bool shift = i == 2 && j < 2;
            const float a = want[8 + i][j] - (shift ? l[kJitter + j] : 0), b = r[32 + 4 * i + j] - (shift ? r[kJitter + j] : 0);
            proj = std::max(proj, std::fabs(a - b));
        }
    CheckState& s = g_checkState;
    s.viewMax = std::max(s.viewMax, rot);
    s.moveMax = std::max(s.moveMax, move);
    s.projMax = std::max(s.projMax, proj);
    // Metres: the world position in float is a few millimetres off some ten kilometres from the origin.
    const bool good = rot < 1e-4f && move < 0.01f && proj < 1e-4f;
    if (good) {
        if (!s.good++)
            Log("MVR four views: the right eye's camera made from the left eye's is right (rotation within %.1e, position "
                "%.1e m, projection %.1e)",
                rot, move, proj);
        g_checkOk = true;
        return;
    }
    g_checkOk = false;
    snprintf(g_checkWhy, sizeof(g_checkWhy),
             "the right eye's camera made from the left eye's is wrong (rotation by %.2e, position %.2e m, projection %.2e)", rot,
             move, proj);
    if (!s.bad++) Log("MVR four views: WARNING: %s; checked again in %llu frames", g_checkWhy, (unsigned long long)kCheckEvery);
}

}  // namespace

// ---------------------------------------------------------------- shaders

void NoteVs(ID3D11VertexShader* shader, const void* code, size_t len) {
    if (!t_making) Guard("NoteVs", [&] { Note(shader, code, len, false); });
}
void NotePs(ID3D11PixelShader* shader, const void* code, size_t len) {
    if (!t_making) Guard("NotePs", [&] { Note(shader, code, len, true); });
}

void Forget(ID3D11DeviceChild* shader) {
    if (!shader || t_making) return;
    Guard("Forget", [&] {
        std::unique_lock lock(g_m);
        if (g_shaders.erase(shader)) g_gen.fetch_add(1, std::memory_order_acq_rel);
    });
}

void NoteLayout(ID3D11InputLayout* il, const D3D11_INPUT_ELEMENT_DESC* e, UINT n, const void* code, size_t len) {
    if (!il || t_making) return;
    Guard("NoteLayout", [&] {
        bool instance = false;
        for (UINT i = 0; i < n; ++i)
            instance = instance || (e[i].InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA && e[i].InstanceDataStepRate);
        if (!instance && !g_layoutCount.load(std::memory_order_relaxed)) return;
        std::unique_lock lock(g_m);
        g_layouts.erase(il);
        if (instance) {
            auto l = std::make_shared<LayoutCode>();
            l->e.assign(e, e + n);
            for (UINT i = 0; i < n; ++i) l->names.push_back(e[i].SemanticName);
            for (UINT i = 0; i < n; ++i) l->e[i].SemanticName = l->names[i].c_str();
            l->code.assign((const uint8_t*)code, (const uint8_t*)code + len);
            g_layouts[il] = std::move(l);
        }
        g_layoutCount = (uint32_t)g_layouts.size();
        g_layoutGen.fetch_add(1, std::memory_order_release);
    });
}

const Shader& Vs(ID3D11VertexShader* vs, ID3D11Device* dev) { return Get(vs, false, dev); }
const Shader& Ps(ID3D11PixelShader* ps, ID3D11Device* dev) { return Get(ps, true, dev); }
const Shader& PairVs(ID3D11VertexShader* vs, bool corner, ID3D11Device* dev) { return Get(vs, false, dev, corner ? WayPairsCorner : WayPairs); }
const Shader& PairPs(ID3D11PixelShader* ps, ID3D11Device* dev) { return Get(ps, true, dev, WayPairs); }
void PsAndPair(ID3D11PixelShader* ps, ID3D11Device* dev, bool wantPair, const Shader*& outPs, const Shader*& outPair) {
    Code* code = ps ? Find(ps, true) : nullptr;
    if (!code) {
        outPs = &g_missing;
        outPair = wantPair ? &g_missing : nullptr;
        return;
    }
    outPs = &GetCode(code, true, dev, WayFour);
    outPair = wantPair ? &GetCode(code, true, dev, WayPairs) : nullptr;
}
void MakePairsToo(bool on, bool corner) {
    g_pairsToo = on;
    g_pairsCorner = corner;
}
void MakeAhead(ID3D11DeviceContext* c) {
    if (!c || g_sync || !g_aheadOn) return;
    Guard("the shaders made ahead", [&] {
        ComPtr<ID3D11Device> own;
        c->GetDevice(&own);
        ID3D11Device* const dev = own.Get();
        static ID3D11Device* asked = nullptr;  // only compared
        static bool can = false;
        if (asked != dev) {
            asked = dev;
            D3D11_FEATURE_DATA_D3D11_OPTIONS3 o{};
            can = SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS3, &o, sizeof(o))) &&
                  o.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer;
        }
        if (!can) return;
        const unsigned ways = !g_pairsToo ? 1 : g_pairsCorner ? 3 : 2;
        if (ways != g_aheadWays) {
            g_aheadWays = ways;
            g_aheadAt = 0;
        }
        Code* now[kAheadPerFrame];
        size_t n = 0;
        {
            std::shared_lock lock(g_m);
            while (n < kAheadPerFrame && g_aheadAt < g_all.size()) now[n++] = g_all[g_aheadAt++];
        }
        for (size_t i = 0; i < n; ++i) {
            const Way pairs = PairsWay(now[i]->pixel);
            if (g_pairsToo && !now[i]->way[pairs].queued) Queue(now[i], pairs, dev, true);
            if (!now[i]->way[WayFour].queued) Queue(now[i], WayFour, dev, true);
        }
    });
}
bool Making() { return t_making; }

bool ReadsCamera(ID3D11VertexShader* vs) {
    Code* c = vs ? Find(vs, false) : nullptr;
    if (!c) return false;
    if (c->camera < 0) {
        std::vector<dxbc::ConstantRead> reads;
        c->camera = 0;
        if (dxbc::ReadConstants(c->bytes.data(), c->bytes.size(), reads))
            for (const dxbc::ConstantRead& r : reads) c->camera |= r.slot == kCameraSlot;
    }
    return c->camera == 1;
}

bool HasLayouts() { return g_layoutCount.load(std::memory_order_acquire) != 0; }
uint32_t LayoutGen() { return g_layoutGen.load(std::memory_order_acquire); }
ID3D11InputLayout* Layout(ID3D11InputLayout* il, unsigned views, ID3D11Device* dev, bool& failed) {
    failed = false;
    if (!il || !g_layoutCount.load(std::memory_order_acquire) || views < 2 || views > kViews) return nullptr;
    std::shared_ptr<LayoutCode> l;
    {
        std::shared_lock lock(g_m);
        if (auto it = g_layouts.find(il); it != g_layouts.end()) l = it->second;
    }
    if (!l) return nullptr;
    if (!l->twin[views] && !l->failed[views]) {
        std::vector<D3D11_INPUT_ELEMENT_DESC> e = l->e;
        for (D3D11_INPUT_ELEMENT_DESC& x : e)
            if (x.InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA) x.InstanceDataStepRate *= views;
        t_making = true;
        l->failed[views] = FAILED(dev->CreateInputLayout(e.data(), (UINT)e.size(), l->code.data(), l->code.size(), &l->twin[views]));
        t_making = false;
    }
    failed = l->failed[views];
    return l->twin[views].Get();
}

// ---------------------------------------------------------------- constants

void SetEyes(const Eyes& eyes) {
    g_eyes = eyes;
    if (g_eyes.valid && !Between(eyes.view[0], eyes.view[1], g_e, g_t)) {
        g_eyes.valid = false;
        g_eyes.why = "the engine's cameras of the two eyes do not fit together";
    }
    for (int k = 0; k < 2 && g_eyes.valid; ++k)
        if (!(std::fabs(eyes.proj[k][0]) > 1e-3f) || !(std::fabs(eyes.proj[k][5]) > 1e-3f)) {
            g_eyes.valid = false;
            g_eyes.why = "the engine's projection of an eye is none";
        }
}
const char* EyesWhy() { return g_eyes.valid ? nullptr : g_eyes.why; }

bool ObjectRows(float jx, float jy, float vs[kVsRows][4]) {
    if (!g_eyes.valid) return false;
    float left[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, right[16] = {};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) right[4 * i + j] = (float)g_e[i][j];
        right[12 + i] = (float)g_t[i];
    }
    right[15] = 1;
    float proj[2][16];
    memcpy(proj, g_eyes.proj, sizeof(proj));
    for (float(&p)[16] : proj) {
        p[8] += jx;
        p[9] += jy;
    }
    dxbc::EyeMatrices m;
    if (!dxbc::MakeEyeMatrices(left, proj[0], right, proj[1], m)) return false;
    const dxbc::MvrVsPatchOptions o = VsOptions();
    memcpy(vs[o.EyeClipRow()], m.clip, sizeof(m.clip));
    memcpy(vs[o.EyeClipOffsetRow()], m.clipOffset, sizeof(m.clipOffset));
    memcpy(vs[o.EyeViewRow()], m.view, sizeof(m.view));
    return true;
}

static bool PutRows(ID3D11DeviceContext1* c, int set, const StaticRows& rows, Rows& base) {
    if (!Ensure(c)) return false;
    FrameCb& f = g_frameCb[set];
    if (g_frameIn == set) g_frameIn = -1;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) f.e[i][j] = (float)g_e[i][j];
        f.e[i][3] = (float)g_t[i];
    }
    for (int k = 0; k < 2; ++k) {
        const float *p = g_eyes.proj[k], v[4] = {p[0], p[5], p[8], p[9]};
        memcpy(k ? f.projR : f.projL, v, sizeof(v));
    }
    memcpy(f.vs, rows.vs, sizeof(f.vs));
    memcpy(f.ps, rows.ps, sizeof(f.ps));
    c->UpdateSubresource(g_g.base[set][0].Get(), 0, nullptr, rows.vs, 0, 0);
    c->UpdateSubresource(g_g.base[set][1].Get(), 0, nullptr, rows.ps, 0, 0);
    base = {g_g.base[set][0].Get(), g_g.base[set][1].Get()};
    return true;
}
bool BeginRows(ID3D11DeviceContext1* c, const StaticRows& rows, Rows& base) {
    g_windowN = 0;
    g_frameIn = -1;
    return PutRows(c, 0, rows, base);
}
bool SecondRows(ID3D11DeviceContext1* c, const StaticRows& rows, Rows& base) {
    for (int k = 0; k < g_windowN; ++k)
        if (g_windows[k].set == 1) g_windows[k] = Window{nullptr, 0, 0, -1};
    return PutRows(c, 1, rows, base);
}

bool RowsFor(ID3D11DeviceContext1* c, int set, ID3D11Buffer* window, UINT first, UINT num, Rows& out, const char** why) {
    if (!window) return *why = "no camera constants bound", false;
    const Window w{window, first, num, set};
    int k = 0;
    while (k < g_windowN && !(g_windows[k] == w)) ++k;
    if (k == g_windowN) {
        for (k = 0; k < g_windowN && g_windows[k].set >= 0;) ++k;
        if (k >= (int)kMaxWindows) return *why = "more camera windows in a pass than expected", false;
        if (g_frameIn != set) c->UpdateSubresource(g_g.frame.Get(), 0, nullptr, &g_frameCb[set], 0, 0);
        g_frameIn = set;
        Dispatch(c, g_g.rows.Get(), window, first, num, g_g.vsUav.Get(), g_g.psUav.Get());
        c->CopyResource(g_g.vsCb[k].Get(), g_g.vsWork.Get());
        c->CopyResource(g_g.psCb[k].Get(), g_g.psWork.Get());
        g_windows[k] = w;
        g_windowN = std::max(g_windowN, k + 1);
    }
    out = {g_g.vsCb[k].Get(), g_g.psCb[k].Get()};
    return true;
}

ID3D11Buffer* SunFor(ID3D11DeviceContext1* c, int stage, ID3D11Buffer* window, UINT first, UINT num, UINT at) {
    if (!window || stage < 0 || stage > 1 || at + 1 >= kSunRows * 4 || !g_g.dev) return nullptr;
    g_frameCb[0].sun[0] = at;
    g_frameCb[0].sun[1] = kSunRows;
    c->UpdateSubresource(g_g.frame.Get(), 0, nullptr, &g_frameCb[0], 0, 0);
    g_frameIn = 0;
    Dispatch(c, g_g.sun.Get(), window, first, num, g_g.sunUav.Get(), nullptr);
    c->CopyResource(g_g.sunCb[stage].Get(), g_g.sunWork.Get());
    return g_g.sunCb[stage].Get();
}

void RightCamera(const float* left, const Eyes& eyes, float out[21][4]) {
    D3 e;
    double t[3];
    memset(out, 0, 21 * 4 * sizeof(float));
    if (!Between(eyes.view[0], eyes.view[1], e, t)) return;
    double view[4][4], viewI[4][4], p[4][4], pi[4][4] = {};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            view[i][j] = left[4 * i + j];
            viewI[i][j] = left[16 + 4 * i + j];
            p[i][j] = left[32 + 4 * i + j];
        }
    double v[4][3] = {}, vi[3][3] = {}, move[3] = {}, back[3] = {};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 3; ++j) {
            for (int k = 0; k < 3; ++k) v[i][j] += view[i][k] * e[k][j];
            if (i == 3) v[i][j] += t[j];
        }
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) back[i] -= t[k] * e[i][k];
    for (int j = 0; j < 3; ++j)
        for (int k = 0; k < 3; ++k) {
            move[j] += back[k] * viewI[k][j];
            for (int i = 0; i < 3; ++i) vi[i][j] += e[k][i] * viewI[k][j];
        }
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 3; ++j) {
            view[i][j] = v[i][j];
            viewI[i][j] = i < 3 ? vi[i][j] : viewI[3][j] + move[j];
        }
    const float *l = eyes.proj[0], *r = eyes.proj[1];
    p[0][0] *= (double)r[0] / l[0];
    p[1][1] *= (double)r[5] / l[5];
    p[2][0] = r[8] + (p[2][0] - l[8]);
    p[2][1] = r[9] + (p[2][1] - l[9]);
    pi[0][0] = 1 / p[0][0];
    pi[1][1] = 1 / p[1][1];
    pi[2][3] = 1 / p[3][2];
    pi[3][0] = -p[2][0] / (p[0][0] * p[2][3]);
    pi[3][1] = -p[2][1] / (p[1][1] * p[2][3]);
    pi[3][2] = 1 / p[2][3];
    pi[3][3] = -p[2][2] / (p[3][2] * p[2][3]);
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            double vp = 0, vpi = 0;
            for (int k = 0; k < 4; ++k) {
                vp += view[i][k] * p[k][j];
                vpi += pi[i][k] * viewI[k][j];
            }
            out[i][j] = (float)view[i][j];
            out[4 + i][j] = (float)viewI[i][j];
            out[8 + i][j] = (float)p[i][j];
            out[12 + i][j] = (float)vp;
            out[16 + i][j] = (float)vpi;
        }
    for (int j = 0; j < 3; ++j) out[20][j] = (float)(left[184 + j] + move[j]);
    out[20][3] = left[187];
}

// ---------------------------------------------------------------- camera check

void CheckFrame(ID3D11DeviceContext* c, bool wanted) {
    ++g_frame;
    g_checking = -1;
    if (!c) return;
    Guard("the camera check", [&] {
        for (Check& k : g_checks) {
            if (!k.frame || g_frame < k.frame + kCheckRead) continue;
            const bool both = k.have[0] && k.have[1];
            D3D11_MAPPED_SUBRESOURCE m[2] = {};
            int mapped = 0;
            while (both && mapped < 2 &&
                   SUCCEEDED(c->Map(k.staging[mapped].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m[mapped])))
                ++mapped;
            if (mapped == 2) Compare((const float*)m[0].pData, (const float*)m[1].pData, k.eyes);
            for (int i = 0; i < mapped; ++i) c->Unmap(k.staging[i].Get(), 0);
            if (mapped == 2 || !both || g_frame > k.frame + kCheckLost) {
                if (mapped != 2) ++g_checkState.lost;
                k.frame = 0;
            }
        }
        if (!wanted || g_frame < g_checkNext) return;
        for (int i = 0; i < kChecks; ++i)
            if (!g_checks[i].frame) {
                g_checking = i;
                g_checks[i].have[0] = g_checks[i].have[1] = false;
                g_checkNext = g_frame + (g_checkState.good ? kCheckEvery : 10);
                break;
            }
    });
}

bool CheckWants(int eye) {
    if (g_checking < 0 || eye < 0 || eye > 1) return false;
    const Check& k = g_checks[g_checking];
    return !k.have[eye] && g_eyes.valid && (eye == 0 || k.have[0]);
}

void CheckWindow(ID3D11DeviceContext1* c, int eye, ID3D11Buffer* window, UINT first, UINT num) {
    if (!CheckWants(eye) || !window) return;
    Guard("the camera check's copy", [&] {
        Check& k = g_checks[g_checking];
        D3D11_BUFFER_DESC d{};
        window->GetDesc(&d);
        const UINT at = num ? first * 16 : 0;
        if (at + kCameraBytes > d.ByteWidth) return;
        if (!k.staging[eye]) {
            ComPtr<ID3D11Device> dev;
            c->GetDevice(&dev);
            const CD3D11_BUFFER_DESC sd(kCameraBytes, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
            if (FAILED(dev->CreateBuffer(&sd, nullptr, &k.staging[eye]))) return;
        }
        const D3D11_BOX box{at, 0, 0, at + kCameraBytes, 1, 1};
        c->CopySubresourceRegion(k.staging[eye].Get(), 0, 0, 0, 0, window, 0, &box);
        if (!eye) {
            k.eyes = g_eyes;
            k.frame = g_frame;
        }
        k.have[eye] = true;
    });
}

const char* CameraWhy() { return g_checkOk ? nullptr : g_checkWhy; }
CheckState CheckGet() { return g_checkState; }

std::string Describe() {
    size_t codes, bytes;
    {
        std::shared_lock lock(g_m);
        codes = g_codes.size();
        bytes = g_bytes;
    }
    const CheckState& s = g_checkState;
    const uint64_t made = g_made[0] + g_made[1] + g_plain + g_refused[0] + g_refused[1];
    size_t waiting;
    {
        std::lock_guard lock(g_workM);
        waiting = g_ahead.size();
    }
    char b[700];
    snprintf(b, sizeof(b),
             "shaders kept %zu (%.0f MB), made before a draw asked for them %u (%zu waiting), patched for four views VS %llu / PS %llu, PS right as they are %llu, refused VS %llu / "
             "PS %llu (%.2f ms each on the worker); camera checks good %llu, bad %llu, without a result %llu, differences up to "
             "%.1e (rotation), %.1e m, %.1e (projection)",
             codes, bytes / 1048576.0, g_aheadMade.load(std::memory_order_relaxed), waiting, (unsigned long long)g_made[0], (unsigned long long)g_made[1], (unsigned long long)g_plain,
             (unsigned long long)g_refused[0], (unsigned long long)g_refused[1], made ? g_makeUs / 1000.0 / made : 0.0,
             (unsigned long long)s.good, (unsigned long long)s.bad, (unsigned long long)s.lost, s.viewMax, s.moveMax, s.projMax);
    return b;
}

void ResetFault() {
    g_faultWhy = nullptr;
    g_checkNext = 0;
}
const char* FaultWhy() { return g_faultWhy.load(std::memory_order_relaxed); }

void Release() {
    {
        std::lock_guard lock(g_workM);
        g_work.clear();
        g_ahead.clear();
    }
    g_aheadAt = 0;
    for (int i = 0; i < 200; ++i) {  // a shader the worker makes now
        {
            std::lock_guard lock(g_workM);
            if (!g_working) break;
        }
        Sleep(5);
    }
    {
        std::unique_lock lock(g_m);
        for (auto& [key, c] : g_codes)
            for (Patch& t : c->way) {
                t.shader.Reset();
                t.made = t.seen = Shader{};
                t.queued = t.ahead = false;
                t.taken = false;
                t.done = false;
            }
        for (auto& [il, l] : g_layouts)
            for (unsigned v = 0; v <= kViews; ++v) {
                l->twin[v].Reset();
                l->failed[v] = false;
            }
    }
    g_g = Gpu{};
    g_windowN = 0;
    for (Check& k : g_checks) k = Check{};
    g_checking = -1;
}

void TestSync(bool on) { g_sync = on; }
void TestAhead(bool on) { g_aheadOn = on; }
size_t TestAheadLeft() {
    std::shared_lock all(g_m);
    std::lock_guard lock(g_workM);
    return g_all.size() - g_aheadAt + g_ahead.size() + g_work.size() + g_working;
}
void TestMakeFault() { g_testMakeFault = true; }

}  // namespace qvfr::fourviews
