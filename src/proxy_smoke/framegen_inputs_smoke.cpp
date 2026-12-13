// --framegen-inputs: the frame generation inputs (framegen_inputs.h) and their check against images (framegen_check.h)
// on a WARP device, without SteamVR, a GPU and the proxy DLL.
// - Conversion: the engine's uv vectors and linear depth in slices of typeless arrays larger than the view's render,
//   against a CPU reference (signs, scale per render size, distances in metres, non-finite vectors).
// - Pipeline state around the pass, `fresh` over made-up frames (first frame, menu, outer only, a camera jump, another
//   size, a view made again before the submit), the engine's textures let go, nothing kept when off.
// - A made-up world (ground, wall, a box moving on its own) drawn by the CPU from two camera poses, as an outer view
//   and as a focus view whose window moves: the vectors must explain the second image, also on the box; a still world's
//   vectors must equal the head-only motion a frame generator takes out (poses and the window of each frame).
#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <DirectXPackedVector.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "framegen_camera.h"
#include "framegen_check.h"
#include "framegen_inputs.h"

namespace {

using Microsoft::WRL::ComPtr;
using namespace qvfr;
using DirectX::PackedVector::XMConvertFloatToHalf;
using DirectX::PackedVector::XMConvertHalfToFloat;

int g_bad = 0;
void Check(bool ok, const char* what) {
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_bad;
}

ComPtr<ID3D11Device> g_dev;
ComPtr<ID3D11DeviceContext> g_ctx;

constexpr float kFar = 40000, kNear = 0.015f;

// An engine texture: `slices` slices, the data in `slice`, the rest far off.
ComPtr<ID3D11Texture2D> Engine(UINT w, UINT h, UINT slices, UINT slice, DXGI_FORMAT fmt, const void* texels) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = slices;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    const std::vector<uint32_t> other((size_t)w * h, 0x3c003c00u);
    std::vector<D3D11_SUBRESOURCE_DATA> init(slices);
    for (UINT i = 0; i < slices; ++i) init[i] = {i == slice ? texels : other.data(), w * 4, 0};
    ComPtr<ID3D11Texture2D> t;
    g_dev->CreateTexture2D(&d, init.data(), &t);
    return t;
}

std::vector<uint32_t> Texels(ID3D11ShaderResourceView* v) {
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    ComPtr<ID3D11Texture2D> t, s;
    r.As(&t);
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    g_dev->CreateTexture2D(&d, nullptr, &s);
    g_ctx->CopyResource(s.Get(), t.Get());
    std::vector<uint32_t> px((size_t)d.Width * d.Height);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(g_ctx->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return {};
    for (UINT y = 0; y < d.Height; ++y)
        memcpy(&px[(size_t)y * d.Width], (const uint8_t*)m.pData + (size_t)y * m.RowPitch, d.Width * 4);
    g_ctx->Unmap(s.Get(), 0);
    return px;
}

uint32_t Pack(float x, float y) { return XMConvertFloatToHalf(x) | (uint32_t)XMConvertFloatToHalf(y) << 16; }
float HalfX(uint32_t v) { return XMConvertHalfToFloat((uint16_t)v); }
float HalfY(uint32_t v) { return XMConvertHalfToFloat((uint16_t)(v >> 16)); }
float AsFloat(uint32_t v) {
    float f;
    memcpy(&f, &v, 4);
    return f;
}

// A view of w x h in the corner of textures larger by a few texels.
struct Made {
    ComPtr<ID3D11Texture2D> motion, depth;
    fginputs::Source src;
};
Made MakeSource(UINT w, UINT h, const std::vector<uint32_t>& mv, const std::vector<float>& linear) {
    const UINT tw = w + 5, th = h + 3;
    std::vector<uint32_t> a((size_t)tw * th, Pack(1, 1));
    std::vector<float> b((size_t)tw * th, 1.0f);
    for (UINT y = 0; y < h; ++y) {
        memcpy(&a[(size_t)y * tw], &mv[(size_t)y * w], w * 4);
        memcpy(&b[(size_t)y * tw], &linear[(size_t)y * w], w * 4);
    }
    Made m;
    m.motion = Engine(tw, th, 2, 1, DXGI_FORMAT_R16G16_TYPELESS, a.data());
    m.depth = Engine(tw, th, 3, 2, DXGI_FORMAT_R32_TYPELESS, b.data());
    m.src.motion = m.motion.Get();
    m.src.depth = m.depth.Get();
    m.src.motionSlice = 1;
    m.src.depthSlice = 2;
    m.src.width = w;
    m.src.height = h;
    m.src.nearM = kNear;
    m.src.farM = kFar;
    return m;
}

// `gpuFar`: the far plane in a constant buffer (farM then holds another one, which must not be used).
void Conversion(int view, UINT w, UINT h, bool gpuFar) {
    std::vector<uint32_t> mv((size_t)w * h);
    std::vector<float> z((size_t)w * h);
    // A point that moved right and down by (0.01, 0.02) of the image, more towards the corner.
    auto uv = [&](UINT x, UINT y, float out[2]) {
        out[0] = 0.01f + 0.03f * x / w;
        out[1] = 0.02f - 0.05f * y / h;
    };
    auto metres = [&](UINT x, UINT y) { return 0.3f + 0.02f * x * y + 3.0f * y; };
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            float m[2];
            uv(x, y, m);
            mv[(size_t)y * w + x] = Pack(m[0], m[1]);
            z[(size_t)y * w + x] = metres(x, y) / kFar;
        }
    mv[3] = 0x7e007e00u;          // NaN
    mv[4] = 0x7c00u;              // infinity
    z[5] = 0;                     // at the camera
    z[6] = 1;                     // the sky
    Made m = MakeSource(w, h, mv, z);
    ComPtr<ID3D11Buffer> farCb;
    if (gpuFar) {
        const float params[4] = {0.07f, kFar, 0, 0};
        const D3D11_SUBRESOURCE_DATA init{params, 0, 0};
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 16;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        g_dev->CreateBuffer(&bd, &init, &farCb);
        m.src.farBuffer = farCb.Get();
        m.src.farM = 123;
    }
    fginputs::BeginFrame();
    const bool made = fginputs::Make(g_ctx.Get(), view, m.src);
    fginputs::EndFrame(false);
    fginputs::View v;
    char what[160];
    snprintf(what, sizeof(what), "view %d at %ux%u made (far plane from the %s), textures and view of that size, head motion kept", view, w, h,
             gpuFar ? "GPU" : "CPU");
    Check(made && fginputs::Get(view, v) && v.width == w && v.height == h && v.viewWidth == w && v.viewHeight == h &&
              v.headRemoved == 0 && v.depthTerms[0] == 0 && v.depthTerms[1] == kNear,
          what);
    if (!v.motion) return;
    const std::vector<uint32_t> om = Texels(v.motion), od = Texels(v.depth);
    double worstPx = 0, worstRel = 0;
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const size_t i = (size_t)y * w + x;
            if (i >= 3 && i <= 6) continue;
            float e[2];
            uv(x, y, e);
            // Moved right and down: the vector to the frame before points left and up.
            worstPx = std::max({worstPx, std::fabs((double)HalfX(om[i]) + e[0] * w), std::fabs((double)HalfY(om[i]) + e[1] * h)});
            const double dist = v.depthTerms[1] / (AsFloat(od[i]) - v.depthTerms[0]);
            worstRel = std::max(worstRel, std::fabs(dist / metres(x, y) - 1));
        }
    snprintf(what, sizeof(what), "vectors in pixels to the frame before (worst %.4f px), distances (worst %.5f%%)", worstPx,
             worstRel * 100);
    Check(worstPx < 0.02 && worstRel < 1e-4, what);
    Check(om[3] == 0 && om[4] == 0, "non-finite vectors become 0");
    Check(AsFloat(od[5]) == 1.0f && std::fabs(kNear / AsFloat(od[6]) / kFar - 1) < 1e-4, "depth at the camera and at the far plane");
}

void State() {
    ComPtr<ID3D11DeviceContext1> c1;
    g_ctx.As(&c1);
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 1024;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> cb;
    g_dev->CreateBuffer(&bd, nullptr, &cb);
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = 8;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32_FLOAT;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    ComPtr<ID3D11Texture2D> a, b;
    g_dev->CreateTexture2D(&td, nullptr, &a);
    g_dev->CreateTexture2D(&td, nullptr, &b);
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    g_dev->CreateShaderResourceView(a.Get(), nullptr, &srv);
    g_dev->CreateUnorderedAccessView(b.Get(), nullptr, &uav);
    const UINT first = 16, num = 16;
    if (c1) c1->CSSetConstantBuffers1(1, 1, cb.GetAddressOf(), &first, &num);
    g_ctx->CSSetShaderResources(1, 1, srv.GetAddressOf());
    g_ctx->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
    Made m = MakeSource(16, 16, std::vector<uint32_t>(256), std::vector<float>(256, 0.5f));
    fginputs::BeginFrame();
    fginputs::Make(g_ctx.Get(), 3, m.src);
    fginputs::EndFrame(false);
    ComPtr<ID3D11Buffer> cb2;
    ComPtr<ID3D11ShaderResourceView> srv2[2];
    ComPtr<ID3D11UnorderedAccessView> uav2[2];
    ComPtr<ID3D11ComputeShader> cs;
    UINT f = 0, n = 0;
    if (c1) c1->CSGetConstantBuffers1(1, 1, &cb2, &f, &n);
    ID3D11ShaderResourceView* s[2] = {};
    ID3D11UnorderedAccessView* u[2] = {};
    g_ctx->CSGetShaderResources(0, 2, s);
    g_ctx->CSGetUnorderedAccessViews(0, 2, u);
    g_ctx->CSGetShader(&cs, nullptr, nullptr);
    for (int i = 0; i < 2; ++i) {
        srv2[i].Attach(s[i]);
        uav2[i].Attach(u[i]);
    }
    Check((!c1 || (cb2 == cb && f == first && n == num)) && !srv2[0] && srv2[1] == srv && uav2[0] == uav && !uav2[1] && !cs,
          "the compute state is as before the pass (constant buffer offset included)");
    g_ctx->ClearState();
}

int Fresh(int view) {
    fginputs::View v;
    return fginputs::Get(view, v) ? v.fresh : -1;
}

void Freshness() {
    Made a = MakeSource(16, 12, std::vector<uint32_t>(192), std::vector<float>(192, 0.5f));
    Made b = MakeSource(24, 20, std::vector<uint32_t>(480), std::vector<float>(480, 0.5f));
    auto frame = [&](unsigned views, const Made& m, bool cut = false) {
        fginputs::BeginFrame();
        for (int v = 0; v < 4; ++v)
            if (views >> v & 1) fginputs::Make(g_ctx.Get(), v, m.src);
        fginputs::EndFrame(cut);
        return Fresh(0) << 12 | Fresh(1) << 8 | Fresh(2) << 4 | Fresh(3);
    };
    fginputs::Release();
    fginputs::BeginFrame();
    Check(Fresh(0) == -1, "no inputs before the first pass");
    fginputs::EndFrame(false);
    Check(frame(0xF, a) == 0x0000, "first frame of a view: its vectors span an unknown time, not fresh");
    Check(frame(0xF, a) == 0x1111, "second frame: all four fresh");
    fginputs::BeginFrame();
    Check(Fresh(0) == 1, "fresh until the next frame's pass (the generator asks after the submit)");
    fginputs::Make(g_ctx.Get(), 0, a.src);
    Check(Fresh(0) == 0 && Fresh(1) == 1, "a view made for the next frame is not fresh for the submitted one");
    for (int v = 1; v < 4; ++v) fginputs::Make(g_ctx.Get(), v, a.src);
    fginputs::EndFrame(false);
    Check(Fresh(0) == 1 && Fresh(3) == 1, "fresh again once that frame is submitted");
    fginputs::EndFrame(false);
    Check(Fresh(0) == 1, "a second submit of the same frame changes nothing");
    Check(frame(0, a) == 0x0000, "menu or loading (no view drawn): nothing fresh");
    Check(frame(0xF, a) == 0x0000 && frame(0xF, a) == 0x1111, "back on the track: fresh from the second frame on");
    Check(frame(0x3, a) == 0x1100, "outer only: the focus views are not fresh");
    Check(frame(0xF, a) == 0x1100 && frame(0xF, a) == 0x1111, "focus back: fresh from its second frame on");
    Check(frame(0xF, a, true) == 0x0000 && frame(0xF, a) == 0x1111, "camera jump: that frame is not fresh, the next is");
    fginputs::Make(g_ctx.Get(), 2, a.src);
    Check(Fresh(2) == 0, "made again after the submit: not fresh");
    const bool resized = frame(0xF, b) == 0x0000;
    fginputs::View v;
    fginputs::Get(2, v);
    Check(resized && v.width == 24 && v.height == 20 && frame(0xF, b) == 0x1111, "another size: new textures, fresh from the second frame on");
    fginputs::Source bad = b.src;
    bad.width = 4096;
    fginputs::BeginFrame();
    Check(!fginputs::Make(g_ctx.Get(), 0, bad), "a render larger than the textures is refused");
    bad = b.src;
    bad.depthSlice = 7;
    Check(!fginputs::Make(g_ctx.Get(), 0, bad), "a slice that is not there is refused");
    bad = b.src;
    bad.farM = 0;
    Check(!fginputs::Make(g_ctx.Get(), 0, bad), "an unknown far plane is refused");
    fginputs::EndFrame(false);
}

ULONG Refs(IUnknown* u) {
    u->AddRef();
    return u->Release();
}

void Resources() {
    Made a = MakeSource(16, 12, std::vector<uint32_t>(192), std::vector<float>(192, 0.5f));
    const ULONG before = Refs(a.motion.Get());
    for (int i = 0; i < 3; ++i) {
        fginputs::BeginFrame();
        fginputs::Make(g_ctx.Get(), 0, a.src);
        fginputs::EndFrame(false);
    }
    const uint64_t bytes = fginputs::GetStats().bytes;
    const bool held = Refs(a.motion.Get()) > before || bytes > 0;
    for (int i = 0; i < 40; ++i) {
        fginputs::BeginFrame();
        fginputs::EndFrame(false);
    }
    g_ctx->ClearState();
    g_ctx->Flush();
    Check(held && Refs(a.motion.Get()) == before, "an engine texture no longer used is let go");
    fginputs::Request(fginputs::kGenerator, true);
    fginputs::Request(fginputs::kTest, false);
    Check(fginputs::Wanted() && fginputs::GetStats().bytes > 0, "one of two users gone: still on");
    fginputs::Request(fginputs::kGenerator, false);
    fginputs::View v;
    const uint64_t made = fginputs::GetStats().made[0];
    fginputs::BeginFrame();
    const bool off = !fginputs::Make(g_ctx.Get(), 0, a.src);
    fginputs::EndFrame(false);
    Check(off && !fginputs::Wanted() && !fginputs::Get(0, v) && fginputs::GetStats().bytes == 0 &&
              fginputs::GetStats().made[0] == made,
          "nobody asks: no pass, no textures, no inputs");
    fginputs::Request(fginputs::kTest, true);
}

// The frames a camera track calls jumps, over a drive at `speed` m/s with a curve and a head that turns.
void CameraJumps() {
    auto at = [](double x, double z, double yaw) {
        fginputs::Camera c;
        c.known = true;
        c.pos[0] = x;
        c.pos[2] = z;
        const double s = std::sin(yaw), k = std::cos(yaw), r[9] = {k, 0, s, 0, 1, 0, -s, 0, k};
        memcpy(c.rot, r, sizeof(r));
        return c;
    };
    for (const double speed : {15.0, 60.0, 95.0})
        for (const double fps : {36.0, 72.0}) {
            fginputs::CameraTrack t;
            int jumps = 0, late = 0, teleport = 0;
            double s = 0;
            for (int i = 0; i < 400; ++i) {
                // Uneven frames, one of 400 ms; a curve of 80 m radius; the head turns at 250 degrees per second.
                const double dt = i == 100 ? 0.4 : (i % 3 == 0 ? 1.4 : 0.8) / fps;
                s += speed * dt;
                const double a = s / 80, away = i >= 250 ? 500 : 0;
                const bool j = t.Next(at(80 * std::cos(a) + away, 80 * std::sin(a), a + 0.6 * std::sin(i / fps * 7)));
                if (i == 250) {
                    teleport = j;
                } else if (j) {
                    ++jumps;
                    late += i != 100;
                }
            }
            char what[160];
            snprintf(what, sizeof(what), "camera at %.0f m/s, %.0f fps: teleport seen, no jump but the 400 ms frame (%d)", speed,
                     fps, jumps);
            Check(teleport && !late, what);
        }
    fginputs::CameraTrack t;
    t.Next(at(0, 0, 0));
    Check(t.Next(at(0, 0.1, 1.2)), "a turn of 69 degrees in one frame is a jump");
    Check(!t.Next(fginputs::Camera{}) && !t.Next(at(900, 0, 0)), "no jump without a known camera before");
}

// ---------------------------------------------------------------- the made-up world

struct Vec {
    double x, y, z;
};
Vec operator+(Vec a, Vec b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec operator-(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec operator*(Vec a, double k) { return {a.x * k, a.y * k, a.z * k}; }

// x right, y up, z forward; the view's tangents left, right, up, down.
struct Cam {
    Vec pos;
    double yaw, pitch;
    double tan[4];
    Vec ToWorld(Vec v) const {
        const double cp = std::cos(pitch), sp = std::sin(pitch), cy = std::cos(yaw), sy = std::sin(yaw);
        const Vec a{v.x, v.y * cp + v.z * sp, -v.y * sp + v.z * cp};
        return {a.x * cy + a.z * sy, a.y, -a.x * sy + a.z * cy};
    }
    Vec ToView(Vec v) const {
        const double cp = std::cos(pitch), sp = std::sin(pitch), cy = std::cos(yaw), sy = std::sin(yaw);
        const Vec a{v.x * cy - v.z * sy, v.y, v.x * sy + v.z * cy};
        return {a.x, a.y * cp - a.z * sp, a.y * sp + a.z * cp};
    }
    Vec Ray(double u, double v) const { return {tan[0] + u * (tan[1] - tan[0]), tan[2] - v * (tan[2] - tan[3]), 1}; }
    void Project(Vec p, double& u, double& v) const {
        const Vec q = ToView(p - pos);
        u = (q.x / q.z - tan[0]) / (tan[1] - tan[0]);
        v = (tan[2] - q.y / q.z) / (tan[2] - tan[3]);
    }
};

struct Hit {
    Vec p;          // world
    double dist;    // along the view's forward axis
    bool box;
};
constexpr double kBoxZ = 14, kBoxHalf = 1.6;
Hit Trace(const Cam& c, double u, double v, double boxX) {
    const Vec r = c.ToWorld(c.Ray(u, v));
    double t = r.z > 1e-9 ? (70 - c.pos.z) / r.z : 1e9;  // the wall
    if (r.y < -1e-9) t = std::min(t, (-1.2 - c.pos.y) / r.y);
    bool box = false;
    if (r.z > 1e-9) {
        const double tb = (kBoxZ - c.pos.z) / r.z;
        const Vec p = c.pos + r * tb;
        if (tb < t && std::fabs(p.x - boxX) < kBoxHalf && std::fabs(p.y) < 1.1) {
            t = tb;
            box = true;
        }
    }
    return {c.pos + r * t, t, box};
}
double Light(const Hit& h, double boxX) {
    // Painted on the world and on the box; slow along the road, which the view compresses most.
    if (h.box) return 1.0 + 0.8 * std::sin((h.p.x - boxX) * 5 + h.p.y * 4) + 0.1 * std::cos(h.p.y * 3);
    return 1.0 + 0.6 * std::sin(h.p.x * 2) * std::cos(h.p.y * 1.5 + h.p.z * 0.25);
}

struct Drawn {
    std::vector<uint32_t> mv;
    std::vector<float> linear, light;
};
// The image of `now` with the jitter (pixels); vectors as the game stores them: uv now - uv before, without jitter.
Drawn Draw(const Cam& now, const Cam& before, double boxNow, double boxBefore, UINT w, UINT h, const float jitter[2]) {
    Drawn d;
    d.mv.resize((size_t)w * h);
    d.linear.resize((size_t)w * h);
    d.light.resize((size_t)w * h);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const double u = (x + 0.5 - jitter[0]) / w, v = (y + 0.5 - jitter[1]) / h;
            const Hit hit = Trace(now, u, v, boxNow);
            Vec was = hit.p;
            if (hit.box) was.x += boxBefore - boxNow;
            double pu, pv;
            before.Project(was, pu, pv);
            const size_t i = (size_t)y * w + x;
            d.mv[i] = Pack((float)(u - pu), (float)(v - pv));
            d.linear[i] = (float)(hit.dist / kFar);
            d.light[i] = (float)Light(hit, boxNow);
        }
    return d;
}

// The head's own motion at a pixel as a frame generator takes it out: a still point at that distance, seen in the frame
// before with that frame's pose and window, in pixels.
void HeadMotion(const Cam& now, const Cam& before, double x, double y, double dist, UINT w, UINT h, double out[2]) {
    const Vec p = now.pos + now.ToWorld(now.Ray(x / w, y / h) * dist);
    double u, v;
    before.Project(p, u, v);
    out[0] = u * w - x;
    out[1] = v * h - y;
}

void World(int view, const char* name, const Cam& before, const Cam& now, UINT w, UINT h) {
    const float jb[2] = {-0.41f, 0.23f}, jn[2] = {0.37f, -0.31f};
    const double boxBefore = -1.0, boxNow = -0.55;
    const Drawn p = Draw(before, before, boxBefore, boxBefore, w, h, jb), c = Draw(now, before, boxNow, boxBefore, w, h, jn);
    Made m = MakeSource(w, h, c.mv, c.linear);
    m.src.jitter[0] = jn[0];
    m.src.jitter[1] = jn[1];
    fginputs::BeginFrame();
    fginputs::Make(g_ctx.Get(), view, m.src);
    fginputs::EndFrame(false);
    fginputs::View v;
    if (!fginputs::Get(view, v)) {
        Check(false, "the world's view made");
        return;
    }
    const std::vector<uint32_t> om = Texels(v.motion), od = Texels(v.depth);
    fgcheck::Image a, b;
    a.w = b.w = w;
    a.h = b.h = h;
    a.light = c.light;
    b.light = p.light;
    memcpy(a.jitter, v.jitter, sizeof(a.jitter));
    memcpy(b.jitter, jb, sizeof(jb));
    double worst = 0;
    for (size_t i = 0; i < om.size(); ++i) {
        a.mx.push_back(HalfX(om[i]));
        a.my.push_back(HalfY(om[i]));
        a.dist.push_back((float)(v.depthTerms[1] / (AsFloat(od[i]) - v.depthTerms[0])));
        const double x = i % w + 0.5 - v.jitter[0], y = (double)(i / w) + 0.5 - v.jitter[1];
        if (Trace(now, x / w, y / h, boxNow).box) continue;
        double head[2];
        HeadMotion(now, before, x, y, a.dist.back(), w, h, head);
        // The game's 16-bit floats hold a vector to about 1 / 2000 of its length.
        worst = std::max(worst, std::hypot(a.mx.back() - head[0], a.my.back() - head[1]) -
                                    std::hypot(head[0], head[1]) / 1000);
    }
    std::vector<uint8_t> own;
    const fgcheck::Result r = fgcheck::Compare(a, b, &own);
    printf("  %s: moving %s\n  %s: own %s\n  %s: fit median %.4f px, 90%% %.4f px, mean vector %.1f px\n", name,
           fgcheck::Describe(r.moving, false).c_str(), name, fgcheck::Describe(r.own, true).c_str(), name, r.fitMedianPx,
           r.fitP90Px, r.meanPx);
    uint64_t box = 0, found = 0, wrong = 0;
    for (size_t i = 0; i < own.size(); ++i) {
        const bool is = Trace(now, (i % w + 0.5 - jn[0]) / w, ((double)(i / w) + 0.5 - jn[1]) / h, boxNow).box;
        box += is;
        found += is && own[i];
        wrong += !is && own[i];
    }
    char what[200];
    snprintf(what, sizeof(what), "%s: a still world's vectors are the head-only motion (worst %.3f px off beyond the format's precision)", name, worst);
    Check(worst < 0.03, what);
    snprintf(what, sizeof(what), "%s: the vectors explain the image (moving pixels, the box)", name);
    Check(r.ok && r.moving.vectors < 0.25 * r.moving.still && r.own.n > 100 && r.own.vectors < 0.25 * r.own.still &&
              r.own.vectors < 0.5 * r.own.camera,
          what);
    snprintf(what, sizeof(what), "%s: the jitter's sign shows in the image", name);
    Check(r.moving.vectors < 0.8 * r.moving.noJitter && r.moving.noJitter < r.moving.badJitter, what);
    snprintf(what, sizeof(what), "%s: the box found by the fit (%llu of %llu texels, %llu wrong)", name,
             (unsigned long long)found, (unsigned long long)box, (unsigned long long)wrong);
    Check(box > 100 && found > 0.95 * box && wrong < 0.02 * box && r.fitMedianPx < 0.05, what);
}

}  // namespace

int RunFramegenInputs() {
    UINT flags = D3D11_CREATE_DEVICE_DEBUG;
    const D3D_FEATURE_LEVEL want[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, want, 2, D3D11_SDK_VERSION, &g_dev, nullptr,
                                 &g_ctx))) {
        flags = 0;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, want, 2, D3D11_SDK_VERSION, &g_dev, nullptr,
                                     &g_ctx))) {
            printf("no WARP device\n");
            return 1;
        }
    }
    ComPtr<ID3D11InfoQueue> info;
    if (flags) g_dev.As(&info);
    printf("Frame generation inputs (WARP%s)\n", info ? ", debug layer" : "");
    fginputs::SetLog([](const char* line) { printf("  log: %s\n", line); });
    fginputs::Request(fginputs::kTest, true);

    Conversion(0, 96, 80, false);
    Conversion(2, 61, 130, true);  // not a multiple of the thread group, another shape
    State();
    Freshness();
    Resources();
    CameraJumps();

    // The car drives forward and turns, the head turns too; the focus window follows the gaze.
    const Cam before{{0, 0, 0}, 0.00, 0.00, {-1.2, 1.0, 0.9, -1.1}}, now{{0.03, -0.01, 0.9}, 0.035, -0.012, {-1.2, 1.0, 0.9, -1.1}};
    World(0, "outer", before, now, 330, 300);
    Cam fb = before, fn = now;
    const double wb[4] = {-0.30, 0.20, 0.22, -0.20}, wn[4] = {-0.24, 0.26, 0.19, -0.23};
    memcpy(fb.tan, wb, sizeof(wb));
    memcpy(fn.tan, wn, sizeof(wn));
    World(2, "focus", fb, fn, 320, 270);

    fginputs::Request(fginputs::kTest, false);
    Check(fginputs::GetStats().bytes == 0, "all textures released");
    if (info) {
        uint64_t bad = 0;
        for (UINT64 i = 0; i < info->GetNumStoredMessages(); ++i) {
            SIZE_T len = 0;
            info->GetMessage(i, nullptr, &len);
            std::vector<uint8_t> buf(len);
            auto* m = (D3D11_MESSAGE*)buf.data();
            if (FAILED(info->GetMessage(i, m, &len)) || m->Severity > D3D11_MESSAGE_SEVERITY_WARNING) continue;
            ++bad;
            printf("  D3D11: %s\n", m->pDescription);
        }
        Check(!bad, "no errors or warnings from the D3D11 debug layer");
    }
    printf("Frame generation inputs: %s\n", g_bad ? "FAILED" : "ok");
    info.Reset();
    g_ctx.Reset();
    g_dev.Reset();
    return g_bad ? 1 : 0;
}
