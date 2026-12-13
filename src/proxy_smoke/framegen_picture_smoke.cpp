// --framegen, the generated frames: framegen.cpp with its picture (framegen_warp.h) on a WARP device against a fake
// runtime with swapchains, in real time (framegen_fake.h). The "game" draws a pattern that moves by a known number of
// pixels per frame, hands its vectors to framegen_inputs, composes its eyes (compose.h) and copies them into the
// swapchains like OpenComposite; every frame the runtime takes is read back, so the test knows how far each one moved.
#include <windows.h>

#include <d3d11.h>
#include <wrl/client.h>
#ifndef XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D11
#endif
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "../proxy/common.h"
#include "../proxy/compose.h"
#include "../proxy/framegen.h"
#include "../proxy/framegen_capture.h"
#include "../proxy/framegen_inputs.h"
#include "../proxy/framegen_warp.h"
#include "../proxy/gpu.h"
#include "framegen_fake.h"

namespace {

using Microsoft::WRL::ComPtr;
using qvfr::FramegenMode;
namespace fg = qvfr::framegen;
namespace in = qvfr::fginputs;

int g_bad = 0;
void Check(bool ok, const std::string& what) {
    printf("  [%s] %s\n", ok ? "ok" : "FAIL", what.c_str());
    if (!ok) ++g_bad;
}

ComPtr<ID3D11Device> g_dev;
ComPtr<ID3D11DeviceContext> g_ctx;

constexpr UINT kW = 128, kH = 96;                    // the eye
constexpr UINT kOuterW = 64, kOuterH = 48;           // the outer view's render
constexpr UINT kFx = 32, kFy = 24, kFw = 64, kFh = 48;  // the focus window, rendered pixel for pixel
constexpr float kStep = 8;                           // pixels per frame of the game; the right eye the other way
constexpr float kFarM = 20000;

ComPtr<ID3D11Texture2D> Texture(UINT w, UINT h, DXGI_FORMAT format, UINT bind = D3D11_BIND_SHADER_RESOURCE) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.BindFlags = bind;
    ComPtr<ID3D11Texture2D> t;
    g_dev->CreateTexture2D(&d, nullptr, &t);
    return t;
}

using Image = std::vector<uint8_t>;  // the red channel
// A triangle wave along x, moved right by `shift`.
float Wave(float x, float shift) {
    const float p = x - shift, t = p - 32 * std::floor(p / 32);
    return 255 * std::fabs(t / 16 - 1);
}
// How far the image moved on from the pattern at `shift`, as a share of `step` from 0 to 1 (-1: it is not the pattern).
float Moved(const Image& px, float shift, float step) {
    float best = 1e9f, at = -1;
    for (int k = -4; k <= 44; ++k) {
        const float s = k / 40.0f;
        float sum = 0;
        for (UINT y = 8; y < kH - 8; y += 4)
            for (UINT x = 24; x < kW - 24; ++x) sum += std::fabs(px[y * kW + x] - Wave(x + 0.5f, shift + s * step));
        if (sum < best) best = sum, at = s;
    }
    return best / ((kH - 16) / 4 * (kW - 48)) < 8 ? at : -1;
}

// ---------------------------------------------------------------- the runtime

struct FakeChain {
    XrSwapchain h = XR_NULL_HANDLE;
    std::vector<ComPtr<ID3D11Texture2D>> images;
    uint32_t next = 0;
    int acquired = -1, last = -1;  // last: the most recently released image
    bool waited = false;
};
struct Frame {
    XrTime time = 0;
    bool inserted = false;
    uint32_t layers = 0;
    XrPosef pose[2] = {};
    Image eye[2];
};

struct Runtime {
    FakeFrames frames{20'000'000};  // 50 Hz: WARP draws on the CPU
    std::vector<FakeChain> chains;
    std::vector<Frame> shown;
    uint64_t nextHandle = 0x1000;
    bool inWait = false;     // the module's own calls: the game is inside its xrWaitFrame
    int chainErrors = 0;     // swapchain calls out of order
    int moduleCalls = 0;     // swapchain calls of the module
    int failAcquire = 0, timeouts = 0;

    FakeChain* Of(XrSwapchain h) {
        for (FakeChain& c : chains)
            if (c.h == h) return &c;
        ++chainErrors;
        return nullptr;
    }
    void Note(char c) {
        if (!inWait) return;
        ++moduleCalls;
        frames.Note(c);
    }
};
Runtime* g_rt = nullptr;
const XrSession kSession = (XrSession)(uintptr_t)0x78;

XrResult XRAPI_CALL ApiWait(XrSession, const XrFrameWaitInfo*, XrFrameState* s) { return g_rt->frames.Wait(s); }
XrResult XRAPI_CALL ApiBegin(XrSession, const XrFrameBeginInfo*) { return g_rt->frames.Begin(); }
XrResult XRAPI_CALL ApiEnd(XrSession, const XrFrameEndInfo* info) {
    const XrResult r = g_rt->frames.End(info);
    if (XR_FAILED(r)) return r;
    Frame f;
    f.time = info->displayTime;
    f.inserted = g_rt->inWait;
    f.layers = info->layerCount;
    auto p = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[0]);
    for (int e = 0; e < 2; ++e) {
        f.pose[e] = p->views[e].pose;
        FakeChain* c = g_rt->Of(p->views[e].subImage.swapchain);
        if (!c || c->acquired >= 0 || c->last < 0) {
            ++g_rt->chainErrors;
            continue;
        }
        D3D11_TEXTURE2D_DESC d{};
        c->images[c->last]->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> s;
        g_dev->CreateTexture2D(&d, nullptr, &s);
        g_ctx->CopyResource(s.Get(), c->images[c->last].Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(g_ctx->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) continue;
        f.eye[e].resize((size_t)d.Width * d.Height);
        for (UINT y = 0; y < d.Height; ++y)
            for (UINT x = 0; x < d.Width; ++x)
                f.eye[e][(size_t)y * d.Width + x] = ((const uint8_t*)m.pData)[(size_t)y * m.RowPitch + 4 * x];
        g_ctx->Unmap(s.Get(), 0);
    }
    g_rt->shown.push_back(std::move(f));
    return r;
}
XrResult XRAPI_CALL ApiImages(XrSwapchain h, uint32_t capacity, uint32_t* count, XrSwapchainImageBaseHeader* to) {
    FakeChain* c = g_rt->Of(h);
    if (!c) return XR_ERROR_HANDLE_INVALID;
    *count = (uint32_t)c->images.size();
    if (!capacity) return XR_SUCCESS;
    auto* im = reinterpret_cast<XrSwapchainImageD3D11KHR*>(to);
    for (uint32_t i = 0; i < *count; ++i) im[i].texture = c->images[i].Get();
    return XR_SUCCESS;
}
XrResult XRAPI_CALL ApiAcquire(XrSwapchain h, const XrSwapchainImageAcquireInfo*, uint32_t* index) {
    FakeChain* c = g_rt->Of(h);
    if (!c) return XR_ERROR_HANDLE_INVALID;
    if (g_rt->inWait && g_rt->failAcquire > 0) {
        --g_rt->failAcquire;
        return XR_ERROR_RUNTIME_FAILURE;
    }
    if (c->acquired >= 0) ++g_rt->chainErrors;
    *index = c->next;
    c->acquired = (int)c->next;
    c->next = (c->next + 1) % (uint32_t)c->images.size();
    c->waited = false;
    g_rt->Note('a');
    return XR_SUCCESS;
}
XrResult XRAPI_CALL ApiWaitImage(XrSwapchain h, const XrSwapchainImageWaitInfo*) {
    FakeChain* c = g_rt->Of(h);
    if (!c) return XR_ERROR_HANDLE_INVALID;
    if (c->acquired < 0 || c->waited) ++g_rt->chainErrors;
    if (g_rt->inWait && g_rt->timeouts > 0) {
        --g_rt->timeouts;
        return XR_TIMEOUT_EXPIRED;
    }
    c->waited = true;
    g_rt->Note('i');
    return XR_SUCCESS;
}
XrResult XRAPI_CALL ApiRelease(XrSwapchain h, const XrSwapchainImageReleaseInfo*) {
    FakeChain* c = g_rt->Of(h);
    if (!c) return XR_ERROR_HANDLE_INVALID;
    if (c->acquired < 0 || !c->waited) ++g_rt->chainErrors;
    c->last = c->acquired;
    c->acquired = -1;
    g_rt->Note('r');
    return XR_SUCCESS;
}

// ---------------------------------------------------------------- the game and OpenComposite

// What the game does in a frame.
struct Does {
    bool image = true;    // composes its eyes (a menu does not)
    bool vectors = true;  // its TAA draws them
    bool cut = false;     // the camera jumps
    int workMs = 26;
};

struct Game {
    XrSwapchain chain[2] = {};
    ComPtr<ID3D11Texture2D> outer, focus, motion, depth, plain;
    XrCompositionLayerProjectionView views[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                 {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    int number = 0, errors = 0, inserted = 0;
    float headX = 0;

    Game() {
        outer = Texture(kW, kH, DXGI_FORMAT_R8G8B8A8_TYPELESS);
        focus = Texture(kFw, kFh, DXGI_FORMAT_R8G8B8A8_TYPELESS);
        plain = Texture(kW, kH, DXGI_FORMAT_R8G8B8A8_TYPELESS);
        motion = Texture(kW, kH, DXGI_FORMAT_R16G16_FLOAT);
        depth = Texture(kW, kH, DXGI_FORMAT_R32_FLOAT);
        projection.viewCount = 2;
        projection.views = views;
        projection.space = (XrSpace)(uintptr_t)0x61;
        MakeChains();
    }
    void MakeChains() {
        for (XrSwapchain& h : chain) {
            FakeChain c;
            c.h = h = (XrSwapchain)(uintptr_t)g_rt->nextHandle++;
            for (int i = 0; i < 3; ++i)
                c.images.push_back(Texture(kW, kH, DXGI_FORMAT_R8G8B8A8_TYPELESS,
                                           D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET));
            g_rt->chains.push_back(c);
            XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
            ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
            ci.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            ci.sampleCount = ci.faceCount = ci.arraySize = ci.mipCount = 1;
            ci.width = kW;
            ci.height = kH;
            fg::SwapchainCreated(h, ci);
        }
    }
    // The largest number of references left on an image of the destroyed swapchains, the test's own apart.
    ULONG DestroyChains() {
        ULONG left = 0;
        for (XrSwapchain& h : chain) {
            fg::SwapchainGone(h);
            for (FakeChain& c : g_rt->chains) {
                if (c.h != h) continue;
                g_ctx->ClearState();
                g_ctx->Flush();
                for (auto& t : c.images) {
                    t->AddRef();
                    left = std::max(left, t->Release() - 1);
                }
            }
            std::erase_if(g_rt->chains, [&](const FakeChain& c) { return c.h == h; });
            h = XR_NULL_HANDLE;
        }
        return left;
    }

    static float Step(int e) { return e ? -kStep : kStep; }
    static float Shift(int e, int n) { return Step(e) * (float)n; }

    void Upload(ID3D11Texture2D* t, UINT w, UINT h, UINT x0, float shift) {
        std::vector<uint32_t> px((size_t)w * h);
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x) {
                const uint32_t v = (uint32_t)std::lround(Wave(x0 + x + 0.5f, shift));
                px[(size_t)y * w + x] = 0xFF000000u | v << 16 | v << 8 | v;
            }
        g_ctx->UpdateSubresource(t, 0, nullptr, px.data(), w * 4, 0);
    }
    void MakeView(int view, UINT w, UINT h, float uvPerFrame) {
        std::vector<float> z((size_t)w * h, 50 / kFarM);
        // R16G16_FLOAT: kStep over a power of two is exact.
        auto half = [](float f) {
            if (f == 0) return (uint16_t)0;
            int e = 0;
            const float m = std::frexp(std::fabs(f), &e);
            return (uint16_t)((f < 0 ? 0x8000 : 0) | (e + 14) << 10 | (int)((m * 2 - 1) * 1024));
        };
        std::vector<uint32_t> v((size_t)w * h, half(uvPerFrame));
        const D3D11_BOX box{0, 0, 0, w, h, 1};
        g_ctx->UpdateSubresource(motion.Get(), 0, &box, v.data(), w * 4, 0);
        g_ctx->UpdateSubresource(depth.Get(), 0, &box, z.data(), w * 4, 0);
        in::Source s;
        s.motion = motion.Get();
        s.depth = depth.Get();
        s.width = w;
        s.height = h;
        s.farM = kFarM;
        if (!in::Make(g_ctx.Get(), view, s)) ++errors;
    }
    void Render(const Does& d) {
        in::Request(in::kGenerator, fg::WantsInputs());
        in::BeginFrame();
        for (int e = 0; e < 2; ++e) {
            ID3D11Texture2D* eye = nullptr;
            if (d.image) {
                if (d.vectors && in::Wanted()) {
                    MakeView(e, kOuterW, kOuterH, Step(e) / kW);
                    MakeView(2 + e, kFw, kFh, Step(e) / kFw);
                }
                Upload(outer.Get(), kW, kH, 0, Shift(e, number));
                Upload(focus.Get(), kFw, kFh, kFx, Shift(e, number));
                qvfr::gpu::OnSubmitTexture(outer.Get());
                qvfr::compose::Layout l;
                l.gridW = l.outerW = kW;
                l.gridH = l.outerH = kH;
                l.focusTexW = l.focusW = kFw;
                l.focusTexH = l.focusH = kFh;
                l.x0 = kFx;
                l.y0 = kFy;
                eye = qvfr::compose::Draw(g_ctx.Get(), e, outer.Get(), focus.Get(), l);
                if (!eye) ++errors;
            } else {
                Upload(plain.Get(), kW, kH, 0, Shift(e, number));
                eye = plain.Get();
            }
            if (e) in::EndFrame(d.cut);
            // OpenComposite's Submit.
            uint32_t i = 0;
            ApiAcquire(chain[e], nullptr, &i);
            ApiWaitImage(chain[e], nullptr);
            if (eye) g_ctx->CopyResource(g_rt->Of(chain[e])->images[i].Get(), eye);
            ApiRelease(chain[e], nullptr);
        }
    }
    void Frame(const Does& d = {}) {
        const XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState st{XR_TYPE_FRAME_STATE};
        XrTime ins = 0;
        g_rt->inWait = true;
        XrResult r = fg::Wait(kSession, &wi, &st, ins);
        g_rt->inWait = false;
        inserted += ins != 0;
        errors += XR_FAILED(r);
        const double t0 = qvfr::NowMs();
        r = g_rt->frames.Begin();
        fg::Began(kSession, r, qvfr::NowMs() - t0);
        ++number;
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(d.workMs);
        Render(d);
        HoldUntil(until);
        for (auto& v : views) {
            const int e = (int)(&v - views);
            v.pose = {{0, 0, 0, 1}, {headX, 1, 0}};
            v.fov = {-0.9f, 0.8f, 0.7f, -0.7f};
            v.subImage.swapchain = chain[e];
            v.subImage.imageRect.extent = {(int32_t)kW, (int32_t)kH};
        }
        const XrCompositionLayerBaseHeader* layers[] = {(const XrCompositionLayerBaseHeader*)&projection};
        XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
        info.displayTime = st.predictedDisplayTime;
        info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        info.layerCount = 1;
        info.layers = layers;
        r = ApiEnd(kSession, &info);
        errors += XR_FAILED(r);
        fg::Ended(kSession, &info, r, st.shouldRender == XR_TRUE);
    }
    int Frames(int n, const Does& d = {}) {
        const int before = inserted;
        for (int i = 0; i < n; ++i) Frame(d);
        return inserted - before;
    }
};

void Mode(FramegenMode m) {
    qvfr::EditCfg([&](qvfr::Config& c) { c.framegenMode = m; });
}

int InLog(const std::string& text) {
    std::ifstream f(qvfr::LogFile(), std::ios::binary);
    const std::string log((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    int n = 0;
    for (size_t at = 0; (at = log.find(text, at)) != std::string::npos; at += text.size()) ++n;
    return n;
}

// The frames shown since `from`, where the first one of the game is its frame `number`.
struct Seen {
    int moved = 0, repeated = 0, wrong = 0, real = 0;
    float least = 9, most = -9;
};
Seen Look(size_t from, int number) {
    Seen s;
    int n = number - 1;
    for (size_t i = from; i < g_rt->shown.size(); ++i) {
        const Frame& f = g_rt->shown[i];
        if (!f.inserted) ++n, ++s.real;
        bool same = f.inserted && i > 0;
        float at[2] = {};
        for (int e = 0; e < 2; ++e) {
            at[e] = f.eye[e].empty() ? -1 : Moved(f.eye[e], Game::Shift(e, n), Game::Step(e));
            same = same && f.eye[e] == g_rt->shown[i - 1].eye[e];
        }
        if (!f.inserted) {
            s.wrong += std::fabs(at[0]) > 0.03f || std::fabs(at[1]) > 0.03f;
        } else if (same) {
            ++s.repeated;
        } else {
            ++s.moved;
            s.wrong += std::fabs(at[0] - at[1]) > 0.06f;
            s.least = std::min({s.least, at[0], at[1]});
            s.most = std::max({s.most, at[0], at[1]});
        }
    }
    return s;
}

// Every generated eye drawn while the runtime has no frame begun: acquire, wait and release of both, then xrBeginFrame
// and xrEndFrame of the inserted frame.
int DrawnInOrder(const std::string& order) {
    int n = 0;
    for (size_t at = 0; (at = order.find("airair", at)) != std::string::npos; at += 6)
        n += order.compare(at + 6, 2, "BE") == 0;
    return n;
}

void Run() {
    Game game;
    auto clean = [&] {
        return g_rt->frames.violations == 0 && g_rt->frames.discarded == 0 && g_rt->chainErrors == 0 && game.errors == 0;
    };
    auto trace = [&](const char* what, const Seen& s) {
        printf("       %s: %d frames of the game, %d moved on by %.2f to %.2f of a step, %d repeated\n", what, s.real,
               s.moved, s.moved ? s.least : 0, s.moved ? s.most : 0, s.repeated);
    };
    auto from = [&] { return g_rt->shown.size(); };

    Mode(FramegenMode::Off);
    std::string plain;
    for (int i = 0; i < 20; ++i) plain += "WBE";
    int n = game.Frames(20);
    Check(n == 0 && clean() && g_rt->frames.order == plain && g_rt->moduleCalls == 0 && !fg::WantsInputs() &&
              !in::Wanted() && qvfr::fgwarp::GetStats().bytes == 0 && in::GetStats().bytes == 0,
          "off: exactly the game's calls, none on its swapchains, no inputs, no textures");

    // 2x.
    g_rt->frames.order.clear();
    Mode(FramegenMode::TwoX);
    size_t at = from();
    int first = game.number + 1;
    n = game.Frames(60);
    Seen s = Look(at, first);
    trace("2x", s);
    Check(clean() && s.wrong == 0 && n >= 45 && fg::FramesPerGameFrame() == 2,
          "2x: " + std::to_string(n) + " frames inserted between 60 of the game, the runtime's and the swapchains' order kept");
    Check(s.moved >= n - 1 && s.least >= 0.3f && s.most <= 0.7f,
          "... both eyes moved on, each its own way, to about the middle of the game's step");
    Check(DrawnInOrder(g_rt->frames.order) == s.moved && g_rt->moduleCalls == 6 * s.moved,
          "... both images acquired, waited for and released before the inserted frame's xrBeginFrame");
    Check(g_rt->shown[at].inserted == false && g_rt->shown[at + 1].inserted == false,
          "... not before the vectors are there");

    // A jump of the camera, one of the head.
    at = from();
    first = game.number + 1;
    const int calls = g_rt->moduleCalls;
    game.Frame();
    game.Frame({.cut = true});
    game.Frames(2);
    game.headX += 2;
    game.Frames(3);
    s = Look(at, first);
    trace("two jumps", s);
    Check(clean() && s.wrong == 0 && s.repeated == 2 && s.moved >= 3 && g_rt->moduleCalls - calls == 6 * s.moved,
          "a camera jump and a moved tracking space: frame N shown again bit for bit, its swapchains left alone");

    // An image that is not free at once.
    g_rt->timeouts = 2;
    at = from();
    first = game.number + 1;
    game.Frames(4);
    s = Look(at, first);
    Check(clean() && s.wrong == 0 && s.moved >= 3 && s.repeated == 0 && g_rt->timeouts == 0,
          "a swapchain image that times out twice: waited for again, the frame is made");

    // The developers' capture: its frames in a row, written while 2x goes on.
    {
        const std::filesystem::path file = qvfr::BaseDir() / L"shots" / L"framegen_test.fgc";
        std::error_code ec;
        std::filesystem::remove(file, ec);
        const bool started = qvfr::fgcapture::Start(file), again = qvfr::fgcapture::Start(file);
        n = game.Frames(60);
        std::ifstream f(file, std::ios::binary);
        char magic[8] = {};
        uint32_t head[2] = {};
        f.read(magic, 8);
        f.read((char*)head, 8);
        size_t expected = 16;
        int inRow = 0;
        XrTime last = 0;
        for (uint32_t i = 0; i < head[0] && f; ++i) {
            qvfr::fgcapture::Header h;
            f.read((char*)&h, sizeof(h));
            const size_t images = ((size_t)h.cw * h.ch * (1 + h.inserted) + 2ull * h.outer.w * h.outer.h +
                                   (h.hasFocus ? 2ull * h.focus.w * h.focus.h : 0)) * 4;
            f.seekg((std::streamoff)images, std::ios::cur);
            expected += sizeof(h) + images;
            inRow += i == 0 || h.beforeTime == last;
            last = h.time;
        }
        f.close();
        Check(started && !again && clean() && n >= 55 && !qvfr::fgcapture::Active() &&
                  !memcmp(magic, qvfr::fgcapture::kMagic, 8) && inRow == qvfr::fgcapture::kFrames &&
                  std::filesystem::file_size(file, ec) == expected,
              "a capture: " + std::to_string(inRow) + " frames in a row in a complete file, 2x goes on");
    }

    // The menu: the game's own rate, then 2x again.
    game.Frames(40, {.image = false, .workMs = 10});
    n = game.Frames(20, {.image = false, .workMs = 10});
    Check(clean() && n == 0 && fg::FramesPerGameFrame() == 1 && fg::WantsInputs(),
          "no composed image (a menu): the game at its own rate, the inputs still asked for");
    n = game.Frames(20);
    Check(clean() && n >= 12 && fg::FramesPerGameFrame() == 2, "back on the track: 2x again");
    game.Frames(40, {.vectors = false, .workMs = 10});
    n = game.Frames(20, {.vectors = false, .workMs = 10});
    Check(clean() && n == 0 && fg::FramesPerGameFrame() == 1, "no motion vectors (MSAA): the game at its own rate");
    Check(InLog("Frame generation: waiting for the track's image") >= 1 &&
              InLog("Frame generation: waiting for the game's motion vectors") >= 1,
          "... each with its reason in the log");
    game.Frames(10);

    // OpenComposite makes its swapchains again (another texture size) between a frame and the next xrWaitFrame.
    const ULONG left = game.DestroyChains();
    game.MakeChains();
    at = from();
    first = game.number + 1;
    n = game.Frames(10);
    s = Look(at, first);
    Check(left == 0, "a swapchain destroyed: nothing of the module's holds its images (" + std::to_string(left) + ")");
    Check(clean() && s.wrong == 0 && !g_rt->shown[at].inserted && n >= 7 && s.moved >= 7,
          "... nothing inserted from it, then 2x on the new one");

    // Pacing only.
    Mode(FramegenMode::Repeat);
    game.Frames(2);
    const int before = g_rt->moduleCalls;
    at = from();
    first = game.number + 1;
    n = game.Frames(10);
    s = Look(at, first);
    Check(clean() && n >= 8 && s.moved == 0 && g_rt->moduleCalls == before && !fg::WantsInputs(),
          "repeat: every inserted frame is the game's last one, no inputs");

    // Off while it runs.
    Mode(FramegenMode::TwoX);
    game.Frames(10);
    const bool had = qvfr::fgwarp::GetStats().bytes > 0 && in::GetStats().bytes > 0;
    Mode(FramegenMode::Off);
    game.Frames(2);
    g_rt->frames.order.clear();
    const int off = g_rt->moduleCalls;
    n = game.Frames(20);
    Check(had && clean() && n == 0 && g_rt->frames.order == plain && g_rt->moduleCalls == off && !in::Wanted() &&
              qvfr::fgwarp::GetStats().bytes == 0 && in::GetStats().bytes == 0,
          "turned off while running: exactly the game's calls again, every texture released");

    // Automatic: a light game leaves 2x after the hold, a heavy one comes back.
    Mode(FramegenMode::Auto);
    qvfr::framegen::NoteGpuMs(2);
    game.Frames(20, {.workMs = 6});
    Check(clean() && fg::FramesPerGameFrame() == 2, "automatic: starts at 2x");
    const double t0 = qvfr::NowMs();
    while (fg::FramesPerGameFrame() == 2 && qvfr::NowMs() - t0 < 12000) game.Frame({.workMs = 6});
    const double held = (qvfr::NowMs() - t0) / 1000;
    n = game.Frames(50, {.workMs = 6});
    Check(clean() && n == 0 && held > 4 && held < 10 && fg::WantsInputs(),
          "... a light game: the full rate after " + std::to_string(held).substr(0, 4) + " s, nothing inserted");
    game.Frames(15, {.workMs = 26});
    n = game.Frames(20, {.workMs = 26});
    Check(clean() && n >= 12 && fg::FramesPerGameFrame() == 2, "... a heavy one: 2x at once");

    // The session restarts.
    fg::SessionEnding(kSession);
    g_rt->frames.EndSession();
    fg::SessionGone();
    Check(clean() && !fg::WantsInputs() && qvfr::fgwarp::GetStats().bytes == 0 && game.DestroyChains() == 0,
          "the session's end: the early wait back, the textures released, the swapchains free");
    game.MakeChains();
    Mode(FramegenMode::TwoX);
    n = game.Frames(20);
    Check(clean() && n >= 12, "the next session: 2x again");

    // Last: off for good after it.
    g_rt->failAcquire = 1000;
    const int errorsBefore = InLog("ERROR: frame generation");
    game.Frames(10);
    n = game.Frames(10);
    Check(clean() && n == 0 && fg::FramesPerGameFrame() == 1 && !fg::WantsInputs() && g_rt->failAcquire == 994 &&
              InLog("ERROR: frame generation") == errorsBefore + 1 && qvfr::fgwarp::GetStats().bytes == 0,
          "images that cannot be had: three tries for each eye, one ERROR, off until the restart, the game without an error");
    fg::SessionEnding(kSession);
    g_rt->frames.EndSession();
    fg::SessionGone();
    Check(game.DestroyChains() == 0 && clean(), "... and the session ends as usual");
}

}  // namespace

int RunFramegenPicture() {
    printf(" the generated frames on a WARP device, in real time (50 Hz)\n");
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g_dev, nullptr,
                                 &g_ctx))) {
        printf("No WARP device\n");
        return 1;
    }
    const qvfr::QuadMode quad = qvfr::Cfg().quadMode;
    qvfr::EditCfg([](qvfr::Config& c) { c.quadMode = qvfr::QuadMode::Quad; });
    in::SetLog([](const char* line) { printf("       log: %s\n", line); });
    g_rt = new Runtime;
    fg::SetApi({ApiWait, ApiBegin, ApiEnd, ApiImages, ApiAcquire, ApiWaitImage, ApiRelease});
    Run();
    Mode(FramegenMode::Off);
    qvfr::EditCfg([&](qvfr::Config& c) { c.quadMode = quad; });
    in::Request(in::kGenerator, false);
    in::SetLog(nullptr);
    delete g_rt;
    g_rt = nullptr;
    qvfr::compose::Release();
    qvfr::gpu::Release();
    g_ctx->ClearState();
    g_ctx->Flush();
    g_ctx.Reset();
    const ULONG left = g_dev.Reset();
    Check(left == 0, "the device goes with the test: no reference left (" + std::to_string(left) + ")");
    return g_bad;
}
