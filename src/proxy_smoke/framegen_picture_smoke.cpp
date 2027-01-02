// --framegen, the whole: framegen.cpp with its presenter and its picture (framegen_warp.h), both devices WARP, against a
// fake runtime with swapchains, in real time (framegen_fake_d3d.h). The "game" draws a pattern that moves by a known
// number of pixels per frame, hands its vectors to framegen_inputs, composes its eyes (compose.h) and copies them into
// the swapchains like OpenComposite, through the calls the OpenXR layer makes; every frame the runtime takes is read
// back, so the test knows which frame of the game it shows and how far it was moved on.
#include <windows.h>

#include <d3d11.h>
#include <wrl/client.h>
#ifndef XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D11
#endif
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "../render/common.h"
#include "../proxy/ini_config.h"
#include "../proxy/compose.h"
#include "../proxy/framegen.h"
#include "../proxy/framegen_capture.h"
#include "../render/framegen_inputs.h"
#include "../proxy/framegen_warp.h"
#include "../render/gpu.h"
#include "framegen_fake_d3d.h"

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

constexpr int64_t kFakePeriod = 20'000'000;  // 50 Hz: WARP draws on the CPU
std::atomic<int> g_prepared{0}, g_heard{0}, g_fresh{0};

// ---------------------------------------------------------------- the calls, as xr_layer.cpp's hooks make them

XrSession g_session = XR_NULL_HANDLE;

XrResult LayerBegin() { return fg::Owns(g_session) ? XR_SUCCESS : FakeXrBegin(g_session, nullptr); }
XrResult LayerEnd(const XrFrameEndInfo* info, bool render) {
    return fg::Owns(g_session) ? fg::End(g_session, info, render) : FakeXrEnd(g_session, info);
}
XrResult LayerCreateSwapchain(const XrSwapchainCreateInfo* info, XrSwapchain* h) {
    XrResult r = XR_SUCCESS;
    return fg::CreateSwapchain(g_session, info, h, r) ? r : FakeXrCreateSwapchain(g_session, info, h);
}
XrResult LayerDestroySwapchain(XrSwapchain h) {
    XrResult r = XR_SUCCESS;
    return fg::DestroySwapchain(h, r) ? r : FakeXrDestroySwapchain(h);
}
XrResult LayerImages(XrSwapchain h, uint32_t n, uint32_t* count, XrSwapchainImageBaseHeader* to) {
    XrResult r = XR_SUCCESS;
    return fg::EnumerateImages(h, n, count, to, r) ? r : FakeXrImages(h, n, count, to);
}
XrResult LayerAcquire(XrSwapchain h, uint32_t* i) {
    XrResult r = XR_SUCCESS;
    return fg::Acquire(h, i, r) ? r : FakeXrAcquire(h, nullptr, i);
}
XrResult LayerWaitImage(XrSwapchain h) {
    XrResult r = XR_SUCCESS;
    return fg::WaitImage(h, r) ? r : FakeXrWaitImage(h, nullptr);
}
XrResult LayerRelease(XrSwapchain h) {
    XrResult r = XR_SUCCESS;
    return fg::Release(h, r) ? r : FakeXrRelease(h, nullptr);
}

// ---------------------------------------------------------------- the game and OpenComposite

constexpr float kPoseStep = 1e-4f;  // metres the head rises per frame of the game: the pose tells the frame
constexpr float kPoseBase = 1;

// What the game does in a frame.
struct Does {
    bool image = true;    // composes its eyes (a menu does not)
    bool vectors = true;  // its TAA draws them
    bool cut = false;     // the camera jumps
    bool turnedFov = false;  // a field of view the warp refuses
    int workMs = 12;
};

struct Game {
    XrSwapchain chain[2] = {}, quadChain = XR_NULL_HANDLE;
    std::vector<ComPtr<ID3D11Texture2D>> images[2], quadImages;
    ComPtr<ID3D11Texture2D> outer, focus, motion, depth, plain;
    XrCompositionLayerProjectionView views[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                 {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    int number = 0, errors = 0;
    float headX = 0;
    XrResult lastWait = XR_SUCCESS, lastEnd = XR_SUCCESS;
    std::vector<int64_t> starts;  // when xrWaitFrame returned

    Game() {
        outer = Texture(kW, kH, DXGI_FORMAT_R8G8B8A8_TYPELESS);
        focus = Texture(kFw, kFh, DXGI_FORMAT_R8G8B8A8_TYPELESS);
        plain = Texture(kW, kH, DXGI_FORMAT_R8G8B8A8_TYPELESS);
        motion = Texture(kW, kH, DXGI_FORMAT_R16G16_FLOAT);
        depth = Texture(kW, kH, DXGI_FORMAT_R32_FLOAT);
        projection.viewCount = 2;
        projection.views = views;
        projection.space = (XrSpace)(uintptr_t)0x61;
        quad.space = (XrSpace)(uintptr_t)0x62;
        quad.size = {1, 1};
    }
    ID3D11Device* StartSession() {
        XrGraphicsBindingD3D11KHR b{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
        b.device = g_dev.Get();
        XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
        ci.next = &b;
        ID3D11Device* dev = nullptr;
        errors += XR_FAILED(fg::CreateSession(XR_NULL_HANDLE, &ci, &g_session, &dev));
        fg::SessionBegun(g_session);
        MakeChains();
        return dev;
    }
    void EndSession() {
        fg::SessionEnding(g_session);
        g_fakeXr->frames.EndSession();
        DestroyChains();
        fg::SessionGone();
        g_fakeXr->DestroySession();
        fg::SessionReleased();
    }
    void MakeChains() {
        for (int k = 0; k < 3; ++k) {
            XrSwapchain& h = k < 2 ? chain[k] : quadChain;
            auto& to = k < 2 ? images[k] : quadImages;
            XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
            ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
            ci.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            ci.sampleCount = ci.faceCount = ci.arraySize = ci.mipCount = 1;
            ci.width = k < 2 ? kW : 32;
            ci.height = k < 2 ? kH : 32;
            errors += XR_FAILED(LayerCreateSwapchain(&ci, &h));
            uint32_t n = 0;
            errors += XR_FAILED(LayerImages(h, 0, &n, nullptr));
            std::vector<XrSwapchainImageD3D11KHR> im(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
            errors += XR_FAILED(LayerImages(h, n, &n, (XrSwapchainImageBaseHeader*)im.data()));
            to.clear();
            for (auto& i : im) to.push_back(i.texture);
        }
        // The overlay is drawn once and shown in every frame, as OpenComposite's.
        Submit(quadChain, quadImages, nullptr);
    }
    void DestroyChains() {
        for (XrSwapchain* h : {&chain[0], &chain[1], &quadChain}) {
            errors += XR_FAILED(LayerDestroySwapchain(*h));
            *h = XR_NULL_HANDLE;
        }
        images[0].clear();
        images[1].clear();
        quadImages.clear();
    }
    void Submit(XrSwapchain h, const std::vector<ComPtr<ID3D11Texture2D>>& to, ID3D11Texture2D* from) {
        uint32_t i = 0;
        errors += XR_FAILED(LayerAcquire(h, &i));
        const XrResult w = LayerWaitImage(h);
        errors += w != XR_SUCCESS;
        if (i >= to.size()) {  // the swapchain was refused
            ++errors;
            return;
        }
        ComPtr<ID3D11Device> dev;
        to[i]->GetDevice(&dev);
        errors += dev != g_dev;  // OpenComposite draws with the game's device
        if (from) g_ctx->CopyResource(to[i].Get(), from);
        errors += XR_FAILED(LayerRelease(h));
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
            Submit(chain[e], images[e], eye);
        }
    }
    void Frame(const Does& d = {}) {
        XrFrameState st{XR_TYPE_FRAME_STATE};
        const XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
        lastWait = fg::Wait(g_session, &wi, &st);
        if (XR_FAILED(lastWait)) return;
        starts.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now().time_since_epoch()).count());
        errors += XR_FAILED(LayerBegin());
        ++number;
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(d.workMs);
        Render(d);
        HoldUntil(until);
        for (auto& v : views) {
            const int e = (int)(&v - views);
            v.pose = {{0, 0, 0, 1}, {headX, kPoseBase + kPoseStep * (float)number, 0}};
            v.fov = {-0.9f, 0.8f, 0.7f, -0.7f};
            if (d.turnedFov) std::swap(v.fov.angleLeft, v.fov.angleRight);
            v.subImage.swapchain = chain[e];
            v.subImage.imageRect.extent = {(int32_t)kW, (int32_t)kH};
        }
        quad.subImage.swapchain = quadChain;
        quad.subImage.imageRect.extent = {32, 32};
        const XrCompositionLayerBaseHeader* layers[] = {(const XrCompositionLayerBaseHeader*)&projection,
                                                        (const XrCompositionLayerBaseHeader*)&quad};
        XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
        info.displayTime = st.predictedDisplayTime;
        info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        info.layerCount = 2;
        info.layers = layers;
        lastEnd = LayerEnd(&info, st.shouldRender == XR_TRUE);
        // OpenComposite's structures are its own again.
        for (auto& v : views) v.subImage.swapchain = XR_NULL_HANDLE;
    }
    void Frames(int n, const Does& d = {}) {
        for (int i = 0; i < n; ++i) Frame(d);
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

// The frames shown from `from` on: which frame of the game, how far it was moved on.
struct Seen {
    int shown = 0, asIs = 0, moved = 0, repeated = 0, skipped = 0, wrong = 0;
    float least = 9, most = -9;  // the moved ones, as shares of the game's step
    int placed = 0;              // the moved ones drawn from where the eyes are then; as they are: from the game's place
    float roughest = 0;          // how far the motion strays from an even one, in steps of the game
};
Seen Look(size_t from, float perSlot) {
    std::lock_guard lock(g_fakeXr->m);
    Seen s;
    int last = -1;
    float lastAt = -1, lastPlace = 0;
    XrTime lastTime = 0;
    for (size_t i = from; i < g_fakeXr->shown.size(); ++i) {
        const FakeXr::Frame& f = g_fakeXr->shown[i];
        if (f.layers != 2 || f.eye[0].empty() || f.eye[1].empty()) {
            ++s.wrong;
            continue;
        }
        const int n = (int)std::lround((f.pose[0].position.y - kPoseBase) / kPoseStep);
        float at[2];
        for (int e = 0; e < 2; ++e) at[e] = Moved(f.eye[e], Game::Shift(e, n), Game::Step(e));
        s.wrong += at[0] < -0.03f || std::fabs(at[0] - at[1]) > 0.06f;
        ++s.shown;
        const float expected = at[0] < 0.03f ? 0 : kFakeHeadMps * (float)kFakePeriod / 1e9f;
        s.placed += std::fabs(std::remainder(f.pose[0].position.x - expected, 2.0f)) < 2e-5f &&
                    f.pose[0].position.x == f.pose[1].position.x;
        const bool same = n == last && std::fabs(at[0] - lastAt) < 0.03f;
        if (same) {
            ++s.repeated;
        } else if (at[0] < 0.03f) {
            ++s.asIs;
        } else {
            ++s.moved;
            s.least = std::min(s.least, at[0]);
            s.most = std::max(s.most, at[0]);
        }
        if (last >= 0 && n > last + 1) s.skipped += n - last - 1;
        const float place = (float)n + at[0];
        if (last >= 0) {
            const float slots = std::round((float)(f.time - lastTime) / (float)kFakePeriod);
            s.roughest = std::max(s.roughest, std::fabs(place - lastPlace - perSlot * slots));
        }
        last = n;
        lastAt = at[0];
        lastPlace = place;
        lastTime = f.time;
    }
    return s;
}

// The average time between the game's frames since its `from`th, in refreshes.
double Interval(const Game& game, size_t from) {
    return (double)(game.starts.back() - game.starts[from]) / (double)(game.starts.size() - 1 - from) / (double)kFakePeriod;
}

void Run() {
    FakeXr& rt = *g_fakeXr;
    Game game;
    auto clean = [&] {
        std::lock_guard lock(rt.m);
        return rt.frames.violations == 0 && rt.frames.discarded == 0 && rt.chainErrors == 0 && rt.collisions == 0 &&
               game.errors == 0;
    };
    auto trace = [&](const char* what, const Seen& s) {
        printf("       %s: %d refreshes: %d frames of the game, %d moved on by %.2f to %.2f of a step, %d repeated, %d of the "
               "game's not seen; off an even motion by %.2f at most\n", what, s.shown, s.asIs, s.moved, s.moved ? s.least : 0,
               s.moved ? s.most : 0, s.repeated, s.skipped, s.roughest);
    };

    // Off: the layer's calls are the runtime's.
    Mode(FramegenMode::Off);
    ID3D11Device* dev = game.StartSession();
    std::string plain;
    for (int i = 0; i < 20; ++i) plain += "WBE";
    game.Frames(20);
    bool theirs = true;
    for (int e = 0; e < 2; ++e) {
        const FakeXr::Chain* c = rt.Of(game.chain[e]);
        theirs = theirs && c && c->images.size() == game.images[e].size();
        for (size_t i = 0; theirs && i < c->images.size(); ++i) theirs = c->images[i] == game.images[e][i];
    }
    Check(clean() && dev == g_dev.Get() && rt.dev == g_dev && !fg::Owns(g_session) && theirs && rt.made == 3 &&
              rt.acquires == 41 && rt.frames.order == plain && rt.frames.lastWaitThread == GetCurrentThreadId(),
          "off: the session on the game's device, OpenComposite with the runtime's own images, exactly the game's calls");
    Check(!fg::WantsInputs() && !in::Wanted() && qvfr::fgwarp::GetStats().bytes == 0 && in::GetStats().bytes == 0,
          "... no inputs, no textures");
    Mode(FramegenMode::TwoX);
    rt.frames.order.clear();
    game.Frames(20);
    Check(clean() && rt.frames.order == plain && fg::Now() == fg::Block::Restart && !fg::WantsInputs(),
          "turned on in that session: nothing changes until the restart");
    game.EndSession();
    Check(clean() && rt.destroyed == 3, "... it ends as usual");

    // 2x.
    rt.leftRefs = 0;  // there the game had the images
    rt.frames.order.clear();
    dev = game.StartSession();
    Check(clean() && rt.made == 6 && rt.frames.order.empty(),
          "on: the swapchains made before the game's first xrWaitFrame come before the runtime's frames");
    Check(dev && dev != g_dev.Get() && rt.dev.Get() == dev && fg::Owns(g_session) && game.images[0].size() == 2,
          "on: the runtime got a device of ours, OpenComposite two stand-ins of the game's for an eye");
    game.Frames(20);
    size_t at = rt.Shown(), start = game.starts.size();
    game.Frames(60);
    Seen s = Look(at, 0.5f);
    trace("2x", s);
    double interval = Interval(game, start);
    Check(clean() && s.wrong == 0 && fg::FramesPerGameFrame() == 2 && interval > 1.9 && interval < 2.15,
          "2x: the game at half the refresh (a frame in " + std::to_string(interval).substr(0, 4) + "), the runtime's and the "
          "swapchains' order kept");
    Check(s.asIs + s.moved >= s.shown - 4 && s.asIs >= 50 && s.moved >= 50 && s.least >= 0.3f && s.most <= 0.7f &&
              s.skipped <= 1,
          "... every refresh something new: a frame of the game, then that one moved on to about the middle of its step");

    Check(s.placed >= s.shown - 4, "... the moved ones from where the eyes are then, the game's from its own place (" +
                                       std::to_string(s.placed) + " of " + std::to_string(s.shown) + ")");

    // A game whose frames take longer than a refresh.
    game.Frames(10, {.workMs = 30});
    at = rt.Shown();
    start = game.starts.size();
    game.Frames(60, {.workMs = 30});
    s = Look(at, 0.5f);
    trace("2x, a frame of 1.5 refreshes", s);
    interval = Interval(game, start);
    Check(clean() && s.wrong == 0 && interval < 2.15 && s.asIs + s.moved >= s.shown - 4 && s.asIs >= 45 && s.roughest < 0.6f,
          "a heavy game (1.5 refreshes a frame): still both in turn, at half the refresh");
    game.Frames(10, {.workMs = 46});
    at = rt.Shown();
    game.Frames(40, {.workMs = 46});
    s = Look(at, 0.42f);
    trace("2x, a frame of 2.3 refreshes", s);
    Check(clean() && s.wrong == 0 && s.repeated <= s.shown / 20 && s.asIs >= 20, "one slower than half the refresh: still no refresh repeated");
    game.Frames(20);

    // A jump of the camera, one of the head.
    at = rt.Shown();
    game.Frames(2);
    game.Frame({.cut = true});
    game.Frames(2);
    game.headX += 2;
    game.Frames(6);
    s = Look(at, 0.5f);
    trace("two jumps", s);
    Check(clean() && s.wrong == 0 && s.repeated >= 1 && s.repeated <= 4 && s.moved >= 6,
          "a camera jump and a moved tracking space: those frames shown again, not moved");

    // An image that is not free at once.
    {
        std::lock_guard lock(rt.m);
        rt.timeouts = 2;
    }
    game.Frames(10);
    Check(clean() && rt.timeouts == 0, "a swapchain image that times out twice: waited for again");

    // The developers' capture: its frames in a row, written while 2x goes on.
    {
        const std::filesystem::path file = qvfr::BaseDir() / L"shots" / L"framegen_test.fgc";
        std::error_code ec;
        std::filesystem::remove(file, ec);
        fg::CaptureTo(file);
        game.Frames(70);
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
        Check(clean() && !memcmp(magic, qvfr::fgcapture::kMagic, 8) && inRow == qvfr::fgcapture::kFrames &&
                  std::filesystem::file_size(file, ec) == expected,
              "a capture: " + std::to_string(inRow) + " frames in a row in a complete file, 2x goes on");
    }

    // The menu: the game's own rate, then 2x again.
    game.Frames(40, {.image = false, .workMs = 5});
    at = rt.Shown();
    start = game.starts.size();
    game.Frames(40, {.image = false, .workMs = 5});
    s = Look(at, 1);
    trace("a menu", s);
    interval = Interval(game, start);
    Check(clean() && s.wrong == 0 && s.moved == 0 && s.asIs >= 36 && interval < 1.1 && fg::FramesPerGameFrame() == 1 &&
              fg::WantsInputs(),
          "no composed image (a menu): the game at its own rate, the inputs still asked for");
    game.Frames(20);
    Check(clean() && fg::FramesPerGameFrame() == 2, "back on the track: 2x again");
    game.Frames(50, {.vectors = false, .workMs = 5});
    Check(clean() && fg::FramesPerGameFrame() == 1, "no motion vectors (MSAA): the game at its own rate");
    Check(InLog("Frame generation: waiting for the track's image") >= 1 &&
              InLog("Frame generation: waiting for the game's motion vectors") >= 1,
          "... each with its reason in the log");
    game.Frames(10);

    // OpenComposite makes its swapchains again (another texture size), and changes its space.
    {
        const int destroyed = rt.destroyed;
        game.DestroyChains();
        const bool kept = rt.destroyed == destroyed;
        game.MakeChains();
        const XrSpace old = game.projection.space;
        game.projection.space = (XrSpace)(uintptr_t)0x63;
        const bool later = fg::DestroySpace(old), unknown = fg::DestroySpace((XrSpace)(uintptr_t)0x99);
        at = rt.Shown();
        game.Frames(20);
        s = Look(at, 0.5f);
        std::lock_guard lock(rt.m);
        Check(kept && rt.destroyed == destroyed + 3 && rt.leftRefs == 0 && s.wrong == 0,
              "swapchains destroyed: the last frame is shown until the next one, then they go, their images free");
        Check(later && !unknown && rt.goneSpaces.size() == 1 && rt.goneSpaces[0] == old,
              "... a space of that frame too; one that no frame uses goes at once");
    }
    Check(clean(), "... in order");

    // Pacing only.
    Mode(FramegenMode::Repeat);
    game.Frames(5);
    at = rt.Shown();
    game.Frames(20);
    s = Look(at, 0.5f);
    Check(clean() && s.wrong == 0 && s.moved == 0 && s.repeated >= 17 && s.asIs >= 17 && !fg::WantsInputs(),
          "repeat: every frame of the game twice, no inputs");

    // Off while it runs: the game's frames, one for every refresh.
    Mode(FramegenMode::TwoX);
    game.Frames(10);
    const bool had = in::GetStats().bytes > 0;
    Mode(FramegenMode::Off);
    game.Frames(10, {.workMs = 5});
    at = rt.Shown();
    game.Frames(40, {.workMs = 5});
    s = Look(at, 1);
    trace("turned off", s);
    Check(had && clean() && s.wrong == 0 && s.moved == 0 && s.asIs >= 36 && !in::Wanted() && in::GetStats().bytes == 0 &&
              qvfr::fgwarp::GetStats().bytes == 0,
          "turned off while running: the game at its own rate, nothing generated, the textures released");

    // Automatic: a light game leaves 2x after the hold, a heavy one comes back.
    Mode(FramegenMode::Auto);
    qvfr::framegen::NoteGpuMs(2);
    game.Frames(20, {.workMs = 5});
    Check(clean() && fg::FramesPerGameFrame() == 2, "automatic: starts at 2x");
    const double t0 = qvfr::NowMs();
    while (fg::FramesPerGameFrame() == 2 && qvfr::NowMs() - t0 < 12000) game.Frame({.workMs = 5});
    const double held = (qvfr::NowMs() - t0) / 1000;
    game.Frames(10, {.workMs = 5});
    at = rt.Shown();
    game.Frames(50, {.workMs = 5});
    s = Look(at, 1);
    Check(clean() && s.moved == 0 && held > 4 && held < 10 && fg::WantsInputs(),
          "... a light game: the full rate after " + std::to_string(held).substr(0, 4) + " s, nothing generated");
    game.Frames(40, {.workMs = 30});
    Check(clean() && fg::FramesPerGameFrame() == 2, "... a heavy one: 2x at once");

    // What the layer adds and hears.
    {
        uint64_t games = 0, shown = 0, games2 = 0, shown2 = 0;
        fg::Totals(games, shown);
        Mode(FramegenMode::TwoX);
        game.Frames(50);
        fg::Totals(games2, shown2);
        const double ratio = (double)(shown2 - shown) / (double)(games2 - games);
        Check(ratio > 1.8 && ratio < 2.2, "the counters: " + std::to_string(ratio).substr(0, 4) + " new refreshes for a frame");
        Check(g_prepared >= g_heard && g_heard > 1000 && g_fresh > g_heard / 2,
              "the layer sees every frame that goes out, and whether it is new");
    }

    // The session restarts, with a frame begun.
    game.EndSession();
    Check(clean() && !fg::WantsInputs() && qvfr::fgwarp::GetStats().bytes == 0 && rt.leftRefs == 0,
          "the session's end: no wait left in the runtime, the textures released, the swapchains free");
    dev = game.StartSession();
    game.Frames(20);
    Check(clean() && dev != g_dev.Get() && fg::FramesPerGameFrame() == 2, "the next session: 2x again");

    // Swapchains made at any moment of the running frame loop, and in its first frame.
    {
        const int made = rt.made;
        for (int i = 0; i < 8; ++i) {
            game.DestroyChains();
            Work(3 * i);
            game.MakeChains();
            game.Frames(2);
        }
        Check(clean() && rt.made == made + 24 && fg::FramesPerGameFrame() == 2,
              "24 swapchains made while the runtime's frames go on: none while its own thread was busy");
        game.EndSession();
        game.StartSession();
        game.DestroyChains();
        XrFrameState st{XR_TYPE_FRAME_STATE};
        const XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
        game.errors += XR_FAILED(fg::Wait(g_session, &wi, &st));
        game.MakeChains();
        game.Frames(20);
        Check(clean() && fg::FramesPerGameFrame() == 2, "... nor in the first frame of a session");
    }

    // Errors of the runtime.
    {
        std::lock_guard lock(rt.m);
        rt.failEnds = 1;
    }
    bool told = false;
    for (int i = 0; i < 10; ++i) {
        game.Frame();
        told |= game.lastEnd == XR_ERROR_LAYER_INVALID;
    }
    Check(told && XR_SUCCEEDED(game.lastEnd) && clean(), "a frame the runtime refuses: the game is told, the next ones go on");
    {
        std::lock_guard lock(rt.m);
        rt.failWaits = 1;
    }
    game.Frames(5);
    Check(game.lastWait == XR_ERROR_SESSION_LOST, "a lost session: the game's xrWaitFrame says so");
    game.EndSession();
    game.lastWait = XR_SUCCESS;

    // A picture that cannot be drawn.
    game.StartSession();
    game.Frames(20);
    const int errorsBefore = InLog("ERROR: frame generation");
    at = rt.Shown();
    game.Frames(20, {.turnedFov = true});
    s = Look(at + 6, 0.5f);
    Check(clean() && s.wrong == 0 && fg::Now() == fg::Block::Broken && fg::FramesPerGameFrame() == 1 &&
              InLog("ERROR: frame generation") == errorsBefore + 1,
          "generated frames that cannot be drawn: shown as they are, one ERROR, off until the restart");
    game.Frames(5);

    // A runtime that never returns a wait must not hang the session's end.
    rt.frames.hang = true;
    Sleep(60);
    const ULONGLONG from = GetTickCount64();
    fg::SessionEnding(g_session);
    const ULONGLONG ms = GetTickCount64() - from;
    Check(ms < 4000 && InLog("ERROR: frame generation: the runtime did not give a frame call back") == 1,
          "the session's end with a wait that does not come back: goes on after " + std::to_string(ms) + " ms");
    rt.frames.Release();
    Sleep(100);
    game.DestroyChains();
    fg::SessionGone();
    fg::SessionReleased();
}

}  // namespace

int RunFramegenPicture() {
    printf(" the whole on WARP devices, in real time (50 Hz)\n");
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g_dev, nullptr,
                                 &g_ctx))) {
        printf("No WARP device\n");
        return 1;
    }
    const qvfr::QuadMode quad = qvfr::Cfg().quadMode;
    qvfr::EditCfg([](qvfr::Config& c) { c.quadMode = qvfr::QuadMode::Quad; });
    in::SetLog([](const char* line) { printf("       log: %s\n", line); });
    g_fakeXr = new FakeXr(kFakePeriod);  // left to the wait that never came back
    fg::SetApi({FakeXrWait, FakeXrBegin, FakeXrEnd, FakeXrImages, FakeXrAcquire, FakeXrWaitImage, FakeXrRelease,
                FakeXrCreateSession, FakeXrCreateSwapchain, FakeXrDestroySwapchain, FakeXrDestroySpace, FakeXrLocateViews});
    fg::SetPresenting({[](const XrFrameEndInfo* i, bool) { return ++g_prepared, i; }, nullptr,
                       [](XrTime, int64_t period, bool fresh) {
                           g_heard += period == kFakePeriod;
                           g_fresh += fresh;
                       }});
    Run();
    Mode(FramegenMode::Off);
    qvfr::EditCfg([&](qvfr::Config& c) { c.quadMode = quad; });
    in::Request(in::kGenerator, false);
    in::SetLog(nullptr);
    qvfr::compose::Release();
    qvfr::gpu::Release();
    g_ctx->ClearState();
    g_ctx->Flush();
    g_ctx.Reset();
    return g_bad;
}
