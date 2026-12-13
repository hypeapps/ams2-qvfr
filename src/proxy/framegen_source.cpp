#include "framegen_source.h"

#include <DirectXPackedVector.h>
#include <d3d11_1.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "clones.h"
#include "common.h"
#include "dlaa.h"
#include "framegen_camera.h"
#include "framegen_check.h"
#include "framegen_inputs.h"
#include "gpu.h"
#include "hooks.h"
#include "shots.h"
#include "sun_fx.h"

namespace qvfr::fgsource {

namespace {

using Microsoft::WRL::ComPtr;

constexpr int kViews = fginputs::kViews;
constexpr const char* kViewName[kViews] = {"outer L", "outer R", "focus L", "focus R"};
constexpr float kNearM = 0.015f;        // the depth's scale: the near plane the game asks OpenVR for
constexpr int kFarSlots = 3;            // copies of the constants on their way
constexpr uint64_t kFarEvery = 60;      // frames between two reads of the far plane for the log
constexpr int kFarTries = 600;          // TAA frames without it before [dlaa] fsr_far stands in
constexpr int kNoVectorFrames = 3000;   // quad frames without a TAA resolve before the log says why
constexpr size_t kCamView = 0x90;       // camera: view matrix, row vectors
// The check's two frames come this many frames after the shot, whose read-back holds the game up.
constexpr int kCheckDelay = 12;

bool g_dead = false;
bool g_was = false;
std::atomic<int> g_group{-1};
unsigned g_groups = 0;       // bit per view group that ran in the frame
unsigned g_madeNow = 0;      // bit per view made in the frame
int g_withoutVectors = 0;    // quad frames in a row without any view
bool g_reasonLogged = false, g_quadLogged = false;
bool g_viewLogged[kViews] = {};
uint32_t g_gen = 0;          // gpu::Generation the resources belong to

template <class F>
void Protect(const char* where, F&& f) {
    if (g_dead) return;
    unsigned long code = 0;
    __try {
        f();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        g_dead = true;
        Log("ERROR: exception 0x%08lX in the frame generation inputs (%s); off for this session", code, where);
    }
}

// ---------------------------------------------------------------- far plane

struct FarSlot {
    ComPtr<ID3D11Buffer> buf;
    bool waiting = false;
};
FarSlot g_farSlot[kFarSlots];
ComPtr<ID3D11Buffer> g_farPlain, g_farCb;  // this frame's camera constants: the copy, the constant buffer made from it
bool g_farReady = false;                   // g_farCb holds the game's
float g_far = 0;       // metres as last read by the CPU (log), 0 not yet
bool g_farGuess = false;
int g_farMissing = 0;
uint64_t g_frames = 0, g_farFrame = 0;

void TakeFar(ID3D11DeviceContext* c) {
    for (FarSlot& s : g_farSlot) {
        if (!s.waiting) continue;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (c->Map(s.buf.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) != S_OK) continue;
        float v[4];
        memcpy(v, m.pData, sizeof(v));
        c->Unmap(s.buf.Get(), 0);
        s.waiting = false;
        if (!std::isfinite(v[1]) || v[1] < 100 || v[1] > 1e7f) continue;
        if (v[1] != g_far || g_farGuess)
            Log("Frame generation inputs: the game's far plane is %.1f m (camera constants %g %g %g %g)", v[1], v[0], v[1],
                v[2], v[3]);
        g_far = v[1];
        g_farGuess = false;
    }
}

// The camera velocity pass is bound: its pixel shader's first constants go into g_farCb, and at times to the CPU.
void CopyFar(ID3D11DeviceContext* c) {
    ComPtr<ID3D11DeviceContext1> c1;
    if (FAILED(c->QueryInterface(IID_PPV_ARGS(&c1)))) return;
    ComPtr<ID3D11Buffer> cb;
    UINT first = 0, num = 0;
    c1->PSGetConstantBuffers1(0, 1, &cb, &first, &num);
    if (!cb) return;
    D3D11_BUFFER_DESC bd{};
    cb->GetDesc(&bd);
    const UINT start = first * 16;
    if (start + 16 > bd.ByteWidth) return;
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    D3D11_BUFFER_DESC sd{};
    sd.ByteWidth = 16;
    if (!g_farPlain && FAILED(dev->CreateBuffer(&sd, nullptr, &g_farPlain))) return;
    sd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (!g_farCb && FAILED(dev->CreateBuffer(&sd, nullptr, &g_farCb))) return;
    const D3D11_BOX box{start, 0, 0, start + 16, 1, 1};
    c->CopySubresourceRegion(g_farPlain.Get(), 0, 0, 0, 0, cb.Get(), 0, &box);
    c->CopyResource(g_farCb.Get(), g_farPlain.Get());
    g_farReady = true;
    if (g_far > 0 && !g_farGuess && g_frames - g_farFrame < kFarEvery) return;
    FarSlot* free = nullptr;
    for (FarSlot& s : g_farSlot)
        if (!s.waiting) free = &s;
    if (!free) return;
    sd.BindFlags = 0;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (!free->buf && FAILED(dev->CreateBuffer(&sd, nullptr, &free->buf))) return;
    c->CopyResource(free->buf.Get(), g_farPlain.Get());
    free->waiting = true;
    g_farFrame = g_frames;
}

// ---------------------------------------------------------------- camera jumps

std::mutex g_camM;
fginputs::Camera g_camNote;               // under g_camM: noted in this frame
bool g_camOdd = false;          // under g_camM: a matrix that is no rigid view was logged
fginputs::CameraTrack g_camTrack;
int g_cutLogs = 0;
uint64_t g_camFrames = 0;       // submitted frames whose camera was seen

// ---------------------------------------------------------------- shot: images, then the check against the game's

int g_shotBase = -1;  // the shot's first image of ours in this frame, -1 = none
constexpr const char* kShotNames[2 * kViews] = {"fg_motion_outer_l", "fg_motion_outer_r", "fg_motion_focus_l",
                                                "fg_motion_focus_r", "fg_depth_outer_l",  "fg_depth_outer_r",
                                                "fg_depth_focus_l",  "fg_depth_focus_r"};

struct Grab {
    ComPtr<ID3D11Texture2D> tex;
    UINT w = 0, h = 0;
};
struct CheckView {
    Grab light[2], motion, depth;  // light: the frame before's image, this frame's
    float jitter[2][2] = {};
    double terms[2] = {};
};
enum class Check { Idle, Wait, Before, Now, Read };
Check g_check = Check::Idle;
int g_checkWait = 0;
std::unique_ptr<CheckView[]> g_checkView;
std::atomic<bool> g_checkBusy{false};

bool Copy(ID3D11DeviceContext* c, ID3D11Resource* src, UINT slice, UINT w, UINT h, Grab& g) {
    ComPtr<ID3D11Texture2D> t;
    ComPtr<ID3D11Device> dev;
    if (!src || FAILED(src->QueryInterface(IID_PPV_ARGS(&t)))) return false;
    c->GetDevice(&dev);
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    if (d.SampleDesc.Count != 1 || d.Width < w || d.Height < h || slice >= d.ArraySize) return false;
    const UINT sub = D3D11CalcSubresource(0, slice, d.MipLevels);
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = d.MiscFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    g = Grab{};
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &g.tex))) return false;
    const D3D11_BOX box{0, 0, 0, w, h, 1};
    c->CopySubresourceRegion(g.tex.Get(), 0, 0, 0, 0, t.Get(), sub, &box);
    g.w = w;
    g.h = h;
    return true;
}

template <class F>
bool Read(ID3D11DeviceContext* c, const Grab& g, F&& row) {
    D3D11_MAPPED_SUBRESOURCE m{};
    if (!g.tex || FAILED(c->Map(g.tex.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    for (UINT y = 0; y < g.h; ++y) row(y, (const uint8_t*)m.pData + (size_t)y * m.RowPitch);
    c->Unmap(g.tex.Get(), 0);
    return true;
}

bool ReadLight(ID3D11DeviceContext* c, const Grab& g, std::vector<float>& out) {
    out.resize((size_t)g.w * g.h);
    return Read(c, g, [&](UINT y, const uint8_t* p) {
        for (UINT x = 0; x < g.w; ++x) {
            DirectX::PackedVector::XMFLOAT3PK v;
            memcpy(&v, p + 4 * (size_t)x, 4);
            DirectX::XMFLOAT3 f;
            DirectX::XMStoreFloat3(&f, DirectX::PackedVector::XMLoadFloat3PK(&v));
            out[(size_t)y * g.w + x] = 0.2126f * f.x + 0.7152f * f.y + 0.0722f * f.z;
        }
    });
}

// The check's picture: the image in grey, the pixels that count as moving on their own in red.
void WriteMask(const fs::path& path, const fgcheck::Image& im, const std::vector<uint8_t>& own) {
    const uint32_t w = im.w, h = im.h, pitch = (w * 3 + 3) & ~3u;
    std::vector<uint8_t> px((size_t)pitch * h);
    double sum = 0;
    for (float l : im.light) sum += std::isfinite(l) ? l : 0;
    const double mid = std::max(sum / std::max<size_t>(im.light.size(), 1) * 0.5, 1e-9);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const size_t i = (size_t)y * w + x;
            const double v = im.light[i] > 0 ? im.light[i] / (im.light[i] + mid) : 0;
            const uint8_t g = (uint8_t)std::clamp(255 * std::pow(v, 1 / 2.2), 0.0, 255.0);
            uint8_t* d = &px[(size_t)(h - 1 - y) * pitch + x * 3];
            d[0] = d[1] = own[i] ? g / 3 : g;
            d[2] = own[i] ? (uint8_t)(128 + g / 2) : g;
        }
    BITMAPINFOHEADER ih{sizeof(ih), (LONG)w, (LONG)h, 1, 24, BI_RGB, (DWORD)px.size(), 2835, 2835, 0, 0};
    BITMAPFILEHEADER fh{0x4D42, (DWORD)(sizeof(fh) + sizeof(ih) + px.size()), 0, 0, sizeof(fh) + sizeof(ih)};
    std::ofstream f(path, std::ios::binary);
    f.write((const char*)&fh, sizeof(fh));
    f.write((const char*)&ih, sizeof(ih));
    f.write((const char*)px.data(), (std::streamsize)px.size());
}

struct CheckJob {
    int view = 0;
    fgcheck::Image cur, prev;
};

void RunCheck(std::vector<CheckJob>& jobs) {
    const fs::path dir = BaseDir() / L"shots" / Widen(LocalTimeStamp() + "_framegen");
    std::error_code ec;
    fs::create_directories(dir, ec);
    for (CheckJob& j : jobs) {
        std::vector<uint8_t> own;
        const fgcheck::Result r = fgcheck::Compare(j.cur, j.prev, &own);
        const char* name = kViewName[j.view];
        if (!r.ok) {
            Log("Frame generation check, %s: no result", name);
            continue;
        }
        Log("Frame generation check, %s (%ux%u): mean brightness difference to the frame before, %% of the range; moving "
            "pixels: %s", name, j.cur.w, j.cur.h, fgcheck::Describe(r.moving, false).c_str());
        Log("Frame generation check, %s: other cars and the like: %s", name, fgcheck::Describe(r.own, true).c_str());
        Log("Frame generation check, %s: all pixels with detail: %s", name, fgcheck::Describe(r.all, false).c_str());
        Log("Frame generation check, %s: vectors mean %.2f px, longest %.1f px; the still world follows one camera within "
            "%.3f px (median), %.3f px (90%%) over %llu samples; distances: closest %.2f m, median %.1f m; jitter "
            "(%.3f, %.3f), before (%.3f, %.3f) px", name, r.meanPx, r.maxPx, r.fitMedianPx, r.fitP90Px,
            (unsigned long long)r.fitted, r.nearM, r.medianM, j.cur.jitter[0], j.cur.jitter[1], j.prev.jitter[0],
            j.prev.jitter[1]);
        std::string file = std::string("fg_check_") + name + ".bmp";
        std::replace(file.begin(), file.end(), ' ', '_');
        WriteMask(dir / Widen(file), j.cur, own);
        j = CheckJob{};  // its memory before the next view
    }
    Log("Frame generation check: pictures (red: moving on its own) in %s", Narrow(dir.wstring()).c_str());
}

void ReadCheck(ID3D11DeviceContext* c) {
    std::vector<CheckJob> jobs;
    for (int v = 0; v < kViews; ++v) {
        const CheckView& s = g_checkView[v];
        if (!s.motion.tex || !s.depth.tex || !s.light[0].tex || !s.light[1].tex || s.light[0].w != s.light[1].w ||
            s.light[0].h != s.light[1].h) {
            Log("Frame generation check, %s: skipped (not fresh in both frames)", kViewName[v]);
            continue;
        }
        CheckJob j;
        j.view = v;
        const UINT w = s.motion.w, h = s.motion.h;
        const size_t n = (size_t)w * h;
        j.cur.w = j.prev.w = w;
        j.cur.h = j.prev.h = h;
        memcpy(j.prev.jitter, s.jitter[0], sizeof(j.prev.jitter));
        memcpy(j.cur.jitter, s.jitter[1], sizeof(j.cur.jitter));
        j.cur.mx.resize(n);
        j.cur.my.resize(n);
        j.cur.dist.resize(n);
        bool ok = ReadLight(c, s.light[0], j.prev.light) && ReadLight(c, s.light[1], j.cur.light);
        ok = ok && Read(c, s.motion, [&](UINT y, const uint8_t* p) {
                 const auto* t = (const DirectX::PackedVector::HALF*)p;
                 for (UINT x = 0; x < w; ++x) {
                     j.cur.mx[(size_t)y * w + x] = DirectX::PackedVector::XMConvertHalfToFloat(t[2 * x]);
                     j.cur.my[(size_t)y * w + x] = DirectX::PackedVector::XMConvertHalfToFloat(t[2 * x + 1]);
                 }
             });
        ok = ok && Read(c, s.depth, [&](UINT y, const uint8_t* p) {
                 const float* t = (const float*)p;
                 for (UINT x = 0; x < w; ++x) {
                     const double d = t[x] - s.terms[0];
                     j.cur.dist[(size_t)y * w + x] = (float)(d > 1e-12 ? s.terms[1] / d : 1e30);
                 }
             });
        if (ok)
            jobs.push_back(std::move(j));
        else
            Log("Frame generation check, %s: read-back failed", kViewName[v]);
    }
    g_checkView.reset();
    if (jobs.empty()) return;
    g_checkBusy = true;
    try {
        std::thread([jobs = std::move(jobs)]() mutable {
            try {
                RunCheck(jobs);
            } catch (...) {
                Log("Frame generation check: failed (out of memory?)");
            }
            g_checkBusy = false;
        }).detach();
    } catch (...) {
        g_checkBusy = false;
    }
}

void StepCheck(ID3D11DeviceContext* c) {
    switch (g_check) {
        case Check::Wait:
            if (--g_checkWait <= 0) {
                g_checkView = std::make_unique<CheckView[]>(kViews);
                g_check = Check::Before;
            }
            break;
        case Check::Before: g_check = Check::Now; break;
        case Check::Now:
            g_check = Check::Read;
            break;
        case Check::Read:
            g_check = Check::Idle;
            ReadCheck(c);
            break;
        default: break;
    }
}

// The view was made: its images in a shot frame, its part of the check.
void AfterMake(ID3D11DeviceContext* c, int view, ID3D11Resource* colour, UINT slice, UINT w, UINT h) {
    if (g_shotBase < 0 && g_check != Check::Before && g_check != Check::Now) return;
    fginputs::View v;
    if (!fginputs::Get(view, v)) return;
    ComPtr<ID3D11Resource> motion, depth;
    v.motion->GetResource(&motion);
    v.depth->GetResource(&depth);
    if (g_shotBase >= 0) {
        shots::Grab(c, motion.Get(), g_shotBase + view);
        shots::Grab(c, depth.Get(), g_shotBase + kViews + view, 0, true);
    }
    if (g_check != Check::Before && g_check != Check::Now) return;
    const int f = g_check == Check::Now ? 1 : 0;
    CheckView& s = g_checkView[view];
    D3D11_TEXTURE2D_DESC d{};
    ComPtr<ID3D11Texture2D> t;
    if (!colour || FAILED(colour->QueryInterface(IID_PPV_ARGS(&t)))) return;
    t->GetDesc(&d);
    if (d.Format != DXGI_FORMAT_R11G11B10_FLOAT || !Copy(c, colour, slice, w, h, s.light[f])) return;
    memcpy(s.jitter[f], v.jitter, sizeof(v.jitter));
    if (!f) return;
    memcpy(s.terms, v.depthTerms, sizeof(s.terms));
    Copy(c, motion.Get(), 0, w, h, s.motion);
    Copy(c, depth.Get(), 0, w, h, s.depth);
}

// ---------------------------------------------------------------- the views

void MakeView(ID3D11DeviceContext* c, int view, ID3D11Texture2D* motion, UINT motionSlice, ID3D11Texture2D* depth,
              UINT depthSlice, ID3D11Resource* colour, UINT colourSlice, UINT w, UINT h) {
    g_madeNow |= 1u << view;
    if (!g_farReady && !g_farGuess) {
        if (view == 0 && ++g_farMissing >= kFarTries) {
            g_far = Cfg().dlaaFsrFar;
            g_farGuess = true;
            Log("Frame generation inputs: the game's far plane was not found; [dlaa] fsr_far %.0f m instead", g_far);
        }
        return;
    }
    fginputs::Source s;
    s.motion = motion;
    s.motionSlice = motionSlice;
    s.depth = depth;
    s.depthSlice = depthSlice;
    s.width = w;
    s.height = h;
    s.nearM = kNearM;
    s.farBuffer = g_farReady ? g_farCb.Get() : nullptr;
    s.farM = g_far;
    float o[2] = {};
    if (dlaa::FrameJitter(o)) {  // the engine's projection offset moves the image by half of it (jitter_seq.h)
        s.jitter[0] = o[0] * 0.5f;
        s.jitter[1] = o[1] * -0.5f;
    }
    const auto span = (gpu::Span)(gpu::FgInputsOuterL + view);
    gpu::SpanBegin(span);
    const bool ok = fginputs::Make(c, view, s);
    gpu::SpanEnd(span);
    if (!ok) return;
    if (!g_viewLogged[view]) {
        g_viewLogged[view] = true;
        Log("Frame generation inputs: %s: %ux%u from %s, jitter (%.3f, %.3f) px", kViewName[view], w, h,
            dlaa::DlssNow() ? "DLSS's or FSR's inputs" : "the game's TAA", s.jitter[0], s.jitter[1]);
    }
    AfterMake(c, view, colour, colourSlice, w, h);
}

bool TexOf(ID3D11ShaderResourceView* v, ComPtr<ID3D11Texture2D>& tex, UINT& slice, D3D11_TEXTURE2D_DESC& d) {
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    if (!r || FAILED(r.As(&tex))) return false;
    tex->GetDesc(&d);
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
    v->GetDesc(&vd);
    slice = vd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY ? vd.Texture2DArray.FirstArraySlice : 0;
    return d.SampleDesc.Count == 1;
}

DXGI_FORMAT FormatOf(ID3D11ShaderResourceView* v) {
    if (!v) return DXGI_FORMAT_UNKNOWN;
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    v->GetDesc(&d);
    return d.Format;
}

// From sun_fx's draw hooks, before a draw DLSS did not replace.
void OnDraw(ID3D11DeviceContext* c, UINT count) {
    const int view = g_group.load(std::memory_order_relaxed);
    if (count > 6 || view < 0 || c != gpu::Context()) return;
    Protect("draw", [&] {
        ComPtr<ID3D11RenderTargetView> rtv;
        c->OMGetRenderTargets(1, &rtv, nullptr);
        if (!rtv) return;
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        rtv->GetDesc(&rd);
        const bool velocity = rd.Format == DXGI_FORMAT_R16G16_FLOAT;
        const bool resolve = rd.Format == DXGI_FORMAT_R11G11B10_FLOAT && !dlaa::DlssNow();
        if (!velocity && !resolve) return;
        ComPtr<ID3D11ShaderResourceView> srv[6];
        ID3D11ShaderResourceView* raw[6] = {};
        c->PSGetShaderResources(0, 6, raw);
        for (int i = 0; i < 6; ++i) srv[i].Attach(raw[i]);
        if (velocity) {
            if (view == 0 && FormatOf(raw[0]) == DXGI_FORMAT_R32_FLOAT && !raw[1]) CopyFar(c);
            return;
        }
        // The game's TAA resolve (dlaa.cpp IsTaaResolve).
        if (!raw[0] || !raw[1] || FormatOf(raw[2]) != DXGI_FORMAT_R11G11B10_FLOAT ||
            FormatOf(raw[3]) != DXGI_FORMAT_R16G16_FLOAT || FormatOf(raw[5]) != DXGI_FORMAT_R8_UNORM)
            return;
        ComPtr<ID3D11Texture2D> motion, depth, colour;
        UINT ms = 0, ds = 0, cs = 0;
        D3D11_TEXTURE2D_DESC md{}, dd{}, cd{};
        if (!TexOf(raw[3], motion, ms, md) || !TexOf(raw[0], depth, ds, dd) || !TexOf(raw[1], colour, cs, cd) ||
            md.Width != dd.Width || md.Height != dd.Height)
            return;
        clones::RawScope ours;
        MakeView(c, view, motion.Get(), ms, depth.Get(), ds, colour.Get(), cs, dd.Width, dd.Height);
    });
}

// Why a quad frame has no vectors, once per stretch.
void CheckVectors() {
    if (g_groups != 0xF) return;
    if (g_madeNow) {
        if (g_reasonLogged) Log("Frame generation inputs: the game draws motion vectors again");
        g_withoutVectors = 0;
        g_reasonLogged = false;
        return;
    }
    if (++g_withoutVectors < kNoVectorFrames || g_reasonLogged) return;
    g_reasonLogged = true;
    Log("Frame generation inputs: none: the game draws no motion vectors (%d quad frames without its TAA). It draws them "
        "only with TAA on, not with MSAA", g_withoutVectors);
}

void DropResources() {
    for (FarSlot& s : g_farSlot) s = FarSlot{};
    g_farPlain.Reset();
    g_farCb.Reset();
    g_farReady = false;
    g_checkView.reset();
    g_check = Check::Idle;
}

}  // namespace

void OnFrameStart() {
    if (g_dead) {
        if (g_was) {
            g_was = false;
            sunfx::SetDrawWatch(nullptr);
        }
        return;
    }
    Protect("frame", [&] {
        fginputs::Request(fginputs::kDebugSetting, Cfg().framegenInputs);
        const bool on = fginputs::Wanted();
        if (on != g_was) {
            g_was = on;
            fginputs::SetLog([](const char* line) { Log("%s", line); });
            sunfx::SetDrawWatch(on ? &OnDraw : nullptr);
            Log("Frame generation inputs: %s", on ? "on" : "off (textures released)");
            g_far = 0;
            g_farGuess = false;
            g_farMissing = g_withoutVectors = 0;
            g_reasonLogged = g_quadLogged = false;
            std::fill(std::begin(g_viewLogged), std::end(g_viewLogged), false);
            g_camTrack.Reset();
            DropResources();
        }
        if (!on) return;
        if (Cfg().quadMode != QuadMode::Quad && !g_quadLogged) {
            g_quadLogged = true;
            Log("Frame generation inputs: none: they need [quad] mode=quad");
        }
        if (g_gen != gpu::Generation()) {
            g_gen = gpu::Generation();
            DropResources();
            fginputs::Release();
        }
        ++g_frames;
        g_shotBase = -1;
        g_groups = g_madeNow = 0;
        fginputs::BeginFrame();
        if (ID3D11DeviceContext* c = gpu::Context()) {
            clones::RawScope ours;
            TakeFar(c);
            StepCheck(c);
        }
    });
}

void SetGroup(int group) {
    g_group.store(group, std::memory_order_relaxed);
    if (group >= 0) g_groups |= 1u << group;
}

void OnSubmit() {
    if (!fginputs::Wanted()) return;
    Protect("submit", [&] {
        fginputs::Camera now;
        {
            std::lock_guard lock(g_camM);
            now = g_camNote;
            g_camNote = fginputs::Camera{};
        }
        const bool cut = g_camTrack.Next(now);
        g_camFrames += now.known;
        if (cut && g_cutLogs < 10) {
            ++g_cutLogs;
            Log("Frame generation inputs: the camera jumped (%.2f m, %.2f m off its way, turned %.1f degrees): this "
                "frame's vectors are not used", g_camTrack.step, g_camTrack.aside, g_camTrack.turn);
        }
        fginputs::EndFrame(cut);
        CheckVectors();
        if (g_check != Check::Now) return;
        for (int v = 0; v < kViews; ++v) {  // the check needs vectors that span the two frames
            fginputs::View f;
            if (!fginputs::Get(v, f) || !f.fresh) g_checkView[v] = CheckView{};
        }
    });
}

void OnDlaaView(ID3D11DeviceContext* c, int group, ID3D11Resource* motion, ID3D11Resource* depth, ID3D11Resource* colour,
                uint32_t w, uint32_t h) {
    if (!fginputs::Wanted() || group < 0 || group >= kViews) return;
    Protect("DLAA view", [&] {
        ComPtr<ID3D11Texture2D> m, d;
        if (!motion || !depth || FAILED(motion->QueryInterface(IID_PPV_ARGS(&m))) ||
            FAILED(depth->QueryInterface(IID_PPV_ARGS(&d))))
            return;
        clones::RawScope ours;
        MakeView(c, group, m.Get(), 0, d.Get(), 0, colour, 0, w, h);
    });
}

void NoteCamera(const void* camera, int slot) {
    if (slot != 1 || !camera || !fginputs::Wanted()) return;
    float m[16];
    if (!hooks::TryRead((const uint8_t*)camera + kCamView, m, sizeof(m))) return;
    fginputs::Camera n;
    bool ok = true;
    for (int i = 0; i < 3; ++i) {
        double len = 0;
        for (int j = 0; j < 3; ++j) {
            n.rot[3 * i + j] = m[4 * i + j];
            len += (double)m[4 * i + j] * m[4 * i + j];
            n.pos[i] -= (double)m[12 + j] * m[4 * i + j];
        }
        ok &= std::fabs(len - 1) < 0.01 && std::isfinite(n.pos[i]);
    }
    n.known = ok;
    std::lock_guard lock(g_camM);
    if (!ok && !g_camOdd) {
        g_camOdd = true;
        Log("Frame generation inputs: the camera's view matrix is not as expected; camera jumps are not detected");
    }
    g_camNote = n;
}

bool NeedsEngineHooks() { return Cfg().framegenInputs && Cfg().quadMode == QuadMode::Quad; }

int PrepareShot(const char** names, int base, int max) {
    if (!fginputs::Wanted() || g_dead || max < 2 * kViews) return 0;
    for (int i = 0; i < 2 * kViews; ++i) names[base + i] = kShotNames[i];
    g_shotBase = base;
    if (g_check == Check::Idle && !g_checkBusy) {
        g_check = Check::Wait;
        g_checkWait = kCheckDelay;
    }
    return 2 * kViews;
}

void LogStats(bool totals) {
    if (!fginputs::Wanted()) return;
    static fginputs::Stats last;
    static uint64_t lastCam = 0;
    const fginputs::Stats s = fginputs::GetStats();
    const fginputs::Stats z = totals ? fginputs::Stats{} : last;
    std::string views;
    for (int v = 0; v < kViews; ++v) {
        char b[160];
        snprintf(b, sizeof(b), "%s%s fresh %llu (not drawn %llu, not in the frame before %llu, camera jump %llu)",
                 v ? "; " : "", kViewName[v], (unsigned long long)(s.fresh[v] - z.fresh[v]),
                 (unsigned long long)(s.missing[v] - z.missing[v]), (unsigned long long)(s.gap[v] - z.gap[v]),
                 (unsigned long long)(s.cut[v] - z.cut[v]));
        views += b;
    }
    Log("Frame generation inputs%s: %llu frames; %s; failed %llu; camera seen in %llu; far %.0f m%s; textures "
        "%.1f MB",
        totals ? " (session total)" : "", (unsigned long long)(s.frames - z.frames), views.c_str(),
        (unsigned long long)(s.failed - z.failed), (unsigned long long)(g_camFrames - (totals ? 0 : lastCam)), g_far, g_farGuess ? " (a guess)" : "", s.bytes / 1048576.0);
    last = s;
    lastCam = g_camFrames;
}

void Shutdown() {
    sunfx::SetDrawWatch(nullptr);
    fginputs::Request(fginputs::kDebugSetting, false);
    fginputs::Release();
    DropResources();
    g_was = false;
}

}  // namespace qvfr::fgsource
