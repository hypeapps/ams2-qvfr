#include "far_plane.h"

#include <d3d11_1.h>
#include <windows.h>
#include <wrl/client.h>

#include <cmath>
#include <cstring>

#include "clones.h"
#include "common.h"

namespace qvfr::farplane {

namespace {

using Microsoft::WRL::ComPtr;

constexpr int kSlots = 3;         // copies of the constants on their way to the CPU
constexpr uint64_t kEvery = 60;   // frames between two reads for the log

struct Slot {
    ComPtr<ID3D11Buffer> buf;
    bool waiting = false;
};

bool g_dead = false;
uint32_t g_users = 0;
uint32_t g_device = 0;               // gpu::Generation the buffers belong to
Slot g_slot[kSlots];
ComPtr<ID3D11Buffer> g_plain, g_cb;  // the copy of the game's constants, the constant buffer made from it
bool g_ready = false;                // g_cb holds the game's
bool g_taken = false;                // this frame's is copied
float g_far = 0;
bool g_oddLogged = false;
uint64_t g_frames = 0, g_readFrame = 0;

template <class F>
void Protect(const char* where, F&& f) {
    if (g_dead) return;
    unsigned long code = 0;
    __try {
        f();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        g_dead = true;
        Log("ERROR: exception 0x%08lX in the far plane's copy (%s); off for this session", code, where);
    }
}

void Drop() {
    for (Slot& s : g_slot) s = Slot{};
    g_plain.Reset();
    g_cb.Reset();
    g_ready = g_taken = false;
    g_far = 0;
}

void Take(ID3D11DeviceContext* c) {
    for (Slot& s : g_slot) {
        if (!s.waiting) continue;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (c->Map(s.buf.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) != S_OK) continue;
        float v[4];
        memcpy(v, m.pData, sizeof(v));
        c->Unmap(s.buf.Get(), 0);
        s.waiting = false;
        if (!std::isfinite(v[1]) || v[1] < kMinFar) {
            if (!g_oddLogged)
                Log("Far plane: the camera velocity pass's constants are not as expected (%g %g %g %g)", v[0], v[1], v[2], v[3]);
            g_oddLogged = true;
            continue;
        }
        if (v[1] != g_far)
            Log("Far plane: the game's is %.1f m (camera constants %g %g %g %g)", v[1], v[0], v[1], v[2], v[3]);
        g_far = v[1];
    }
}

// The camera velocity pass: R16G16_FLOAT target, the depth in t0 and nothing in t1 (the objects' passes differ there).
bool IsCameraVelocity(ID3D11DeviceContext* c) {
    ComPtr<ID3D11RenderTargetView> rtv;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv) return false;
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rtv->GetDesc(&rd);
    if (rd.Format != DXGI_FORMAT_R16G16_FLOAT) return false;
    ID3D11ShaderResourceView* raw[2] = {};
    c->PSGetShaderResources(0, 2, raw);
    ComPtr<ID3D11ShaderResourceView> srv[2];
    for (int i = 0; i < 2; ++i) srv[i].Attach(raw[i]);
    if (!srv[0] || srv[1]) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    srv[0]->GetDesc(&sd);
    return sd.Format == DXGI_FORMAT_R32_FLOAT;
}

void Copy(ID3D11DeviceContext* c) {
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
    if (!g_plain && FAILED(dev->CreateBuffer(&sd, nullptr, &g_plain))) return;
    sd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (!g_cb && FAILED(dev->CreateBuffer(&sd, nullptr, &g_cb))) return;
    const D3D11_BOX box{start, 0, 0, start + 16, 1, 1};
    c->CopySubresourceRegion(g_plain.Get(), 0, 0, 0, 0, cb.Get(), 0, &box);
    c->CopyResource(g_cb.Get(), g_plain.Get());
    g_ready = g_taken = true;
    if (g_far > 0 && g_frames - g_readFrame < kEvery) return;
    Slot* free = nullptr;
    for (Slot& s : g_slot)
        if (!s.waiting) free = &s;
    if (!free) return;
    sd.BindFlags = 0;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (!free->buf && FAILED(dev->CreateBuffer(&sd, nullptr, &free->buf))) return;
    c->CopyResource(free->buf.Get(), g_plain.Get());
    free->waiting = true;
    g_readFrame = g_frames;
}

}  // namespace

void Request(User who, bool on) {
    const uint32_t was = g_users;
    g_users = on ? g_users | who : g_users & ~(uint32_t)who;
    if (was && !g_users) Protect("release", [&] { Drop(); });
}

bool Wanted() { return g_users && !g_dead; }

void OnFrameStart(ID3D11DeviceContext* c, uint32_t device) {
    if (!Wanted()) return;
    Protect("frame", [&] {
        if (g_device != device) {
            g_device = device;
            Drop();
        }
        ++g_frames;
        g_taken = false;
        if (!c) return;
        clones::RawScope ours;
        Take(c);
    });
}

void OnDraw(ID3D11DeviceContext* c) {
    if (g_taken || !Wanted()) return;
    Protect("draw", [&] {
        if (!IsCameraVelocity(c)) return;
        clones::RawScope ours;
        Copy(c);
    });
}

ID3D11Buffer* Buffer() { return g_ready && Wanted() ? g_cb.Get() : nullptr; }

float Metres() { return g_far; }

}  // namespace qvfr::farplane
