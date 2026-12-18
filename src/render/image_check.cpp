#include "image_check.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "common.h"
#include "image_check_cs.h"  // kImageCheckCS (fxc from shaders/image_check.hlsl)

namespace qvfr::imgcheck {

namespace {

// Matches cbuffer Params in image_check.hlsl.
struct Constants {
    float focusOffset[2], focusScale[2], outerOffset[2], outerScale[2];
    uint32_t encode, pad[3];
};
static_assert(sizeof(Constants) == 48);

constexpr int kSlots = 4;  // readback ring: about 4 measurements may be in flight
constexpr UINT kBytes = kTiles * 2 * sizeof(float);
constexpr int kWarnLines = 20;  // WARNING and "matches again" lines per session; then only the counts

struct Slot {
    ID3D11Buffer* staging = nullptr;
    bool busy = false;
    int eye = 0;
    uint64_t seq = 0;
};

struct Pipeline {
    ID3D11Device* dev = nullptr;  // referenced: the objects below belong to it
    ID3D11ComputeShader* cs = nullptr;
    ID3D11Buffer* tiles = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11SamplerState* sampler = nullptr;
    Slot slot[kSlots];
    uint64_t seq = 0;
    bool failed = false;
    bool mapFailLogged = false;
};

// The compute state Frame changes, saved before and restored after the dispatch.
struct CsState {
    static constexpr UINT kMaxCi = 256;
    ID3D11ComputeShader* cs = nullptr;
    ID3D11ClassInstance* ci[kMaxCi] = {};
    UINT nci = 0;
    ID3D11ShaderResourceView* srv[2] = {};
    ID3D11UnorderedAccessView* uav = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11SamplerState* sampler = nullptr;
};

struct Stats {
    uint64_t measured[2] = {}, compared = 0, flat = 0, bad = 0, focusFlat = 0, warnings = 0, skipped = 0, lost = 0;
    double maeSum = 0;
    float minR = 1;
    std::vector<float> rd;  // compared measurements

    void Add(const Stats& s) {
        for (int e = 0; e < 2; ++e) measured[e] += s.measured[e];
        compared += s.compared;
        flat += s.flat;
        bad += s.bad;
        focusFlat += s.focusFlat;
        warnings += s.warnings;
        skipped += s.skipped;
        lost += s.lost;
        maeSum += s.maeSum;
        minR = std::min(minR, s.minR);
        rd.insert(rd.end(), s.rd.begin(), s.rd.end());
    }
};

Pipeline g_p;  // render thread only
CsState g_state;
double g_intervalMs = 1000;
double g_next[2] = {};
bool g_rightDue = false;  // the left eye was measured: the right one follows in the same frame
bool g_firstLogged[2] = {};
Window g_firstWindow[2];
DXGI_FORMAT g_firstFormat[2] = {};

std::mutex g_sm;  // everything below
Stats g_win, g_tot;
Counts g_counts;
int g_run[2] = {};      // mismatches in a row per eye (Flat does not break a run)
bool g_warned[2] = {};  // a WARNING for the current run was logged
int g_warnLines = 0;

template <class T>
void SafeRelease(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

const char* EyeName(int eye) { return eye ? "right" : "left"; }

// 0: values as stored; 1: linear (an _SRGB view); 2: linear HDR (float formats).
uint32_t Encode(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            return 1;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R11G11B10_FLOAT:
            return 2;
        default:
            return 0;
    }
}

void ReleasePipeline() {
    for (Slot& s : g_p.slot) SafeRelease(s.staging);
    SafeRelease(g_p.cs);
    SafeRelease(g_p.uav);
    SafeRelease(g_p.tiles);
    SafeRelease(g_p.cb);
    SafeRelease(g_p.sampler);
    SafeRelease(g_p.dev);
    g_p = Pipeline{};
}

bool EnsurePipeline(ID3D11Device* dev) {
    if (g_p.dev != dev) {
        ReleasePipeline();
        g_p.dev = dev;
        dev->AddRef();
    }
    if (g_p.failed) return false;
    if (g_p.cs) return true;
    HRESULT hr = dev->CreateComputeShader(kImageCheckCS, sizeof(kImageCheckCS), nullptr, &g_p.cs);
    if (SUCCEEDED(hr)) {
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = kBytes;
        b.Usage = D3D11_USAGE_DEFAULT;
        b.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        b.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        b.StructureByteStride = 2 * sizeof(float);
        hr = dev->CreateBuffer(&b, nullptr, &g_p.tiles);
        for (int i = 0; i < kSlots && SUCCEEDED(hr); ++i) {
            D3D11_BUFFER_DESC s = b;
            s.Usage = D3D11_USAGE_STAGING;
            s.BindFlags = 0;
            s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            hr = dev->CreateBuffer(&s, nullptr, &g_p.slot[i].staging);
        }
    }
    if (SUCCEEDED(hr)) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_UNKNOWN;
        u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = kTiles;
        hr = dev->CreateUnorderedAccessView(g_p.tiles, &u, &g_p.uav);
    }
    if (SUCCEEDED(hr)) {
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = sizeof(Constants);
        b.Usage = D3D11_USAGE_DYNAMIC;
        b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        b.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        hr = dev->CreateBuffer(&b, nullptr, &g_p.cb);
    }
    if (SUCCEEDED(hr)) {
        D3D11_SAMPLER_DESC s{};
        s.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        s.ComparisonFunc = D3D11_COMPARISON_NEVER;
        s.MaxLOD = D3D11_FLOAT32_MAX;
        hr = dev->CreateSamplerState(&s, &g_p.sampler);
    }
    if (FAILED(hr)) {
        ID3D11Device* keep = g_p.dev;
        g_p.dev = nullptr;
        ReleasePipeline();
        g_p.dev = keep;
        g_p.failed = true;
        Log("Image check: cannot create the compute shader and buffers (0x%08lX, device feature level 0x%X); no image "
            "check on this device",
            (unsigned long)hr, (unsigned)dev->GetFeatureLevel());
        return false;
    }
    Log("Image check: ready (cs %zu B, %d x %d tiles over the shown focus window, %d readback buffers, every %.0f ms "
        "per eye; mismatch: structure < %.2f or a uniform focus, WARNING after %d in a row; log only)",
        sizeof(kImageCheckCS), kTilesX, kTilesY, kSlots, g_intervalMs, kBadRd, kWarnRun);
    return true;
}

void SaveCs(ID3D11DeviceContext* c, CsState& s) {
    s.nci = CsState::kMaxCi;
    c->CSGetShader(&s.cs, s.ci, &s.nci);
    c->CSGetShaderResources(0, 2, s.srv);
    c->CSGetUnorderedAccessViews(0, 1, &s.uav);
    c->CSGetConstantBuffers(0, 1, &s.cb);
    c->CSGetSamplers(0, 1, &s.sampler);
}

void RestoreCs(ID3D11DeviceContext* c, CsState& s) {
    c->CSSetShader(s.cs, s.ci, s.nci);
    c->CSSetShaderResources(0, 2, s.srv);
    const UINT keep = (UINT)-1;  // the hidden counter stays as it is
    c->CSSetUnorderedAccessViews(0, 1, &s.uav, &keep);
    c->CSSetConstantBuffers(0, 1, &s.cb);
    c->CSSetSamplers(0, 1, &s.sampler);
    SafeRelease(s.cs);
    for (UINT i = 0; i < s.nci && i < CsState::kMaxCi; ++i) SafeRelease(s.ci[i]);
    s.nci = 0;
    for (auto*& v : s.srv) SafeRelease(v);
    SafeRelease(s.uav);
    SafeRelease(s.cb);
    SafeRelease(s.sampler);
}

double Corr(const float* a, const float* b, int n) {
    double ma = 0, mb = 0;
    for (int i = 0; i < n; ++i) {
        ma += a[i];
        mb += b[i];
    }
    ma /= n;
    mb /= n;
    double ab = 0, aa = 0, bb = 0;
    for (int i = 0; i < n; ++i) {
        const double x = a[i] - ma, y = b[i] - mb;
        ab += x * y;
        aa += x * x;
        bb += y * y;
    }
    const double d = std::sqrt(aa * bb);
    return d > 0 ? ab / d : 0;
}

double Sd(const float* a, int n) {
    double m = 0, q = 0;
    for (int i = 0; i < n; ++i) m += a[i];
    m /= n;
    for (int i = 0; i < n; ++i) q += (a[i] - m) * (a[i] - m);
    return std::sqrt(q / n);
}

void WarnLocked(int eye, const Result& r) {
    ++g_win.warnings;
    ++g_counts.warnings;
    g_warned[eye] = true;
    if (g_warnLines >= kWarnLines) return;
    ++g_warnLines;
    Log("Image check: WARNING: focus image does not match outer (%s eye, %d measurements in a row; structure %.2f, "
        "means %.2f, mean abs error %.3f%s); nothing is turned off%s",
        EyeName(eye), kWarnRun, r.rd, r.r, r.mae, r.kind == Kind::FocusFlat ? ", the focus image is uniform" : "",
        g_warnLines == kWarnLines ? " (further warnings only counted in the stats)" : "");
}

void RecordLocked(int eye, const Result& r) {
    Stats& w = g_win;
    ++w.measured[eye];
    ++g_counts.measured[eye];
    g_counts.last[eye] = r;
    if (r.kind == Kind::Flat) {
        ++w.flat;
        ++g_counts.flat;
        return;
    }
    ++w.compared;
    ++g_counts.compared;
    w.rd.push_back(r.rd);
    w.minR = std::min(w.minR, r.r);
    w.maeSum += r.mae;
    if (r.kind == Kind::Match) {
        if (g_warned[eye] && g_warnLines < kWarnLines) {
            ++g_warnLines;
            Log("Image check: focus image matches outer again (%s eye, structure %.2f, means %.2f, mean abs error %.3f, "
                "after %d mismatches)",
                EyeName(eye), r.rd, r.r, r.mae, g_run[eye]);
        }
        g_run[eye] = 0;
        g_warned[eye] = false;
        return;
    }
    ++w.bad;
    ++g_counts.bad;
    if (r.kind == Kind::FocusFlat) ++w.focusFlat;
    if (++g_run[eye] == kWarnRun) WarnLocked(eye, r);
}

void Measured(int eye, const float* tiles) {
    const Result r = Analyze(tiles);
    if (!g_firstLogged[eye]) {
        g_firstLogged[eye] = true;
        const Window& w = g_firstWindow[eye];
        static const char* const kinds[] = {"match", "MISMATCH", "uniform focus", "uniform outer, not compared"};
        Log("Image check: first %s eye measurement: focus uv (%.4f, %.4f) + %.4f x %.4f, outer uv (%.4f, %.4f) + "
            "%.4f x %.4f, view fmt %d (encode %u): %s, structure %.3f, means %.3f, mean abs error %.3f, deviation "
            "outer %.3f focus %.3f",
            EyeName(eye), w.focusOffset[0], w.focusOffset[1], w.focusScale[0], w.focusScale[1], w.outerOffset[0],
            w.outerOffset[1], w.outerScale[0], w.outerScale[1], (int)g_firstFormat[eye], Encode(g_firstFormat[eye]),
            kinds[(int)r.kind], r.rd, r.r, r.mae, r.sdOuter, r.sdFocus);
    }
    std::lock_guard lock(g_sm);
    RecordLocked(eye, r);
}

// Finished measurements in the order they were made; stops at the first one still on the GPU.
void Poll(ID3D11DeviceContext* ctx) {
    for (;;) {
        Slot* next = nullptr;
        for (Slot& s : g_p.slot)
            if (s.busy && (!next || s.seq < next->seq)) next = &s;
        if (!next) return;
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = ctx->Map(next->staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
        next->busy = false;
        if (FAILED(hr)) {
            if (!g_p.mapFailLogged) {
                g_p.mapFailLogged = true;
                Log("Image check: cannot read a measurement back (0x%08lX); such measurements are counted as lost",
                    (unsigned long)hr);
            }
            std::lock_guard lock(g_sm);
            ++g_win.lost;
            continue;
        }
        float tiles[kTiles * 2];
        memcpy(tiles, m.pData, kBytes);
        ctx->Unmap(next->staging, 0);
        Measured(next->eye, tiles);
    }
}

bool Due(int eye, double now) {
    if (eye == 0) return now >= g_next[0];
    return g_rightDue || now >= g_next[1];
}

}  // namespace

Result Analyze(const float* tiles) {
    float f[kTiles], o[kTiles];
    for (int i = 0; i < kTiles; ++i) {
        f[i] = tiles[i * 2];
        o[i] = tiles[i * 2 + 1];
    }
    Result r;
    r.sdOuter = (float)Sd(o, kTiles);
    r.sdFocus = (float)Sd(f, kTiles);
    double mae = 0;
    for (int i = 0; i < kTiles; ++i) mae += std::fabs(f[i] - o[i]);
    r.mae = (float)(mae / kTiles);
    if (!(r.sdOuter >= kFlatSd)) {  // also NaN
        r.kind = Kind::Flat;
        return r;
    }
    if (!(r.sdFocus >= kFocusFlatRatio * r.sdOuter)) {
        r.kind = Kind::FocusFlat;
        return r;
    }
    r.r = (float)Corr(f, o, kTiles);
    constexpr int kDiffs = kTilesY * (kTilesX - 1) + (kTilesY - 1) * kTilesX;
    float df[kDiffs], dO[kDiffs];
    int n = 0;
    for (int y = 0; y < kTilesY; ++y)
        for (int x = 0; x + 1 < kTilesX; ++x, ++n) {
            df[n] = f[y * kTilesX + x + 1] - f[y * kTilesX + x];
            dO[n] = o[y * kTilesX + x + 1] - o[y * kTilesX + x];
        }
    for (int y = 0; y + 1 < kTilesY; ++y)
        for (int x = 0; x < kTilesX; ++x, ++n) {
            df[n] = f[(y + 1) * kTilesX + x] - f[y * kTilesX + x];
            dO[n] = o[(y + 1) * kTilesX + x] - o[y * kTilesX + x];
        }
    r.rd = (float)Corr(df, dO, kDiffs);
    r.kind = r.rd < kBadRd ? Kind::Mismatch : Kind::Match;
    return r;
}

void Frame(ID3D11DeviceContext* ctx, int eye, ID3D11ShaderResourceView* outer, ID3D11ShaderResourceView* focus,
           DXGI_FORMAT viewFormat, const Window& w) {
    if (!ctx || !outer || !focus || eye < 0 || eye > 1) return;
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    if (!dev) return;
    const bool ready = EnsurePipeline(dev);
    dev->Release();  // the pipeline holds its own reference
    if (!ready) return;
    Poll(ctx);
    const double now = NowMs();
    if (!Due(eye, now)) return;
    g_next[eye] = now + g_intervalMs;
    if (eye == 0) {
        g_rightDue = true;
        g_next[1] = now + g_intervalMs;
    } else {
        g_rightDue = false;
    }
    Slot* slot = nullptr;
    for (Slot& s : g_p.slot)
        if (!s.busy) {
            slot = &s;
            break;
        }
    if (!slot) {
        std::lock_guard lock(g_sm);
        ++g_win.skipped;
        ++g_counts.skipped;
        return;
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(g_p.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    Constants k{};
    memcpy(k.focusOffset, w.focusOffset, sizeof(k.focusOffset));
    memcpy(k.focusScale, w.focusScale, sizeof(k.focusScale));
    memcpy(k.outerOffset, w.outerOffset, sizeof(k.outerOffset));
    memcpy(k.outerScale, w.outerScale, sizeof(k.outerScale));
    k.encode = Encode(viewFormat);
    memcpy(m.pData, &k, sizeof(k));
    ctx->Unmap(g_p.cb, 0);
    if (!g_firstLogged[eye]) {
        g_firstWindow[eye] = w;
        g_firstFormat[eye] = viewFormat;
    }

    SaveCs(ctx, g_state);
    ID3D11ShaderResourceView* srv[2] = {outer, focus};
    const UINT keep = (UINT)-1;
    ctx->CSSetShader(g_p.cs, nullptr, 0);
    ctx->CSSetShaderResources(0, 2, srv);
    ctx->CSSetUnorderedAccessViews(0, 1, &g_p.uav, &keep);
    ctx->CSSetConstantBuffers(0, 1, &g_p.cb);
    ctx->CSSetSamplers(0, 1, &g_p.sampler);
    ctx->Dispatch(kTilesX, kTilesY, 1);
    RestoreCs(ctx, g_state);
    ctx->CopyResource(slot->staging, g_p.tiles);
    slot->busy = true;
    slot->eye = eye;
    slot->seq = ++g_p.seq;
}

void LogStats(bool totals) {
    std::lock_guard lock(g_sm);
    g_tot.Add(g_win);
    const Stats& s = totals ? g_tot : g_win;
    const char* what = totals ? " (session total)" : "";
    if (s.measured[0] + s.measured[1] + s.skipped + s.lost) {
        char rd[160] = "structure not compared";
        if (!s.rd.empty()) {
            std::vector<float> v = s.rd;
            std::sort(v.begin(), v.end());
            const size_t n = v.size();
            snprintf(rd, sizeof(rd), "structure min %.3f, 10th percentile %.3f, median %.3f; means min %.3f; mean abs "
                     "error %.3f",
                     v[0], v[(n - 1) / 10], v[(n - 1) / 2], s.minR, s.maeSum / n);
        }
        char extra[96] = "";
        if (s.skipped || s.lost)
            snprintf(extra, sizeof(extra), "; skipped %llu (no free readback buffer), lost %llu",
                     (unsigned long long)s.skipped, (unsigned long long)s.lost);
        Log("Image check%s: measured L %llu R %llu, compared %llu, uniform outer %llu; %s; mismatches %llu (uniform "
            "focus %llu), warnings %llu%s",
            what, (unsigned long long)s.measured[0], (unsigned long long)s.measured[1], (unsigned long long)s.compared,
            (unsigned long long)s.flat, rd, (unsigned long long)s.bad, (unsigned long long)s.focusFlat,
            (unsigned long long)s.warnings, extra);
        if (totals && !s.rd.empty()) {
            static const float kEdges[] = {0.98f, 0.95f, 0.90f, 0.85f, 0.70f};
            uint64_t h[6] = {};
            for (float x : s.rd) {
                int b = 0;
                while (b < 5 && x < kEdges[b]) ++b;
                ++h[b];
            }
            Log("Image check%s: structure histogram >= 0.98: %llu, 0.95-0.98: %llu, 0.90-0.95: %llu, 0.85-0.90: %llu, "
                "0.70-0.85: %llu, < 0.70: %llu",
                what, (unsigned long long)h[0], (unsigned long long)h[1], (unsigned long long)h[2],
                (unsigned long long)h[3], (unsigned long long)h[4], (unsigned long long)h[5]);
        }
    }
    g_win = Stats{};
}

void Release() {
    ReleasePipeline();
    g_rightDue = false;
    g_next[0] = g_next[1] = 0;
}

void SetIntervalMs(double ms) { g_intervalMs = ms; }

Counts GetCounts() {
    std::lock_guard lock(g_sm);
    return g_counts;
}

}  // namespace qvfr::imgcheck
