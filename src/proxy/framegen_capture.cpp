// Developers: frames for --framegen-replay, see framegen_capture.h.
#include "framegen_capture.h"

#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <vector>

namespace qvfr::fgcapture {

namespace {

using Microsoft::WRL::ComPtr;

constexpr int kSettle = 4;  // generated frames between the last copy and the first read

struct Frame {
    Header h;
    std::vector<ComPtr<ID3D11Texture2D>> images;  // staging, in the file's order
};
struct State {
    bool active = false, failed = false;
    std::filesystem::path path;
    std::vector<Frame> frames;
    std::ofstream file;
    int settle = 0;
    size_t frame = 0, image = 0;
    std::vector<char> row;
};
State g;

bool Copy(ID3D11DeviceContext* c, ID3D11Texture2D* from, const D3D11_BOX& box, Frame& to) {
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    D3D11_TEXTURE2D_DESC d{};
    from->GetDesc(&d);
    d.Width = box.right - box.left;
    d.Height = box.bottom - box.top;
    d.MipLevels = d.ArraySize = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = d.MiscFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> t;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &t))) return false;
    c->CopySubresourceRegion(t.Get(), 0, 0, 0, 0, from, 0, &box);
    to.images.push_back(std::move(t));
    return true;
}

bool CopyView(ID3D11DeviceContext* c, const fgwarp::ViewSource& v, ViewHeader& h, Frame& to) {
    h.w = v.w;
    h.h = v.h;
    memcpy(h.depthTerms, v.depthTerms, sizeof(h.depthTerms));
    memcpy(h.jitter, v.jitter, sizeof(h.jitter));
    memcpy(h.tan, v.tan, sizeof(h.tan));
    memcpy(h.prevTan, v.prevTan, sizeof(h.prevTan));
    h.headInVectors = v.headInVectors;
    for (ID3D11ShaderResourceView* s : {v.motion.Get(), v.depth.Get()}) {
        ComPtr<ID3D11Resource> r;
        ComPtr<ID3D11Texture2D> t;
        s->GetResource(&r);
        if (FAILED(r.As(&t)) || !Copy(c, t.Get(), {0, 0, 0, v.w, v.h, 1}, to)) return false;
    }
    return true;
}

}  // namespace

bool Start(const std::filesystem::path& file) {
    if (g.active) return false;
    g = State{};
    g.active = true;
    g.path = file;
    return true;
}

bool Active() { return g.active; }

void Take(ID3D11DeviceContext* c, const fgwarp::EyeSource& s, ID3D11Texture2D* target, DXGI_FORMAT format,
          float fraction) {
    if (!g.active || g.failed || g.frames.size() >= kFrames) return;
    Frame f;
    Header& h = f.h;
    h.w = s.w;
    h.h = s.h;
    if (g.frames.empty() || g.frames[0].h.w != s.w || g.frames[0].h.h != s.h) {
        g.frames.clear();
        // The focus window and a quarter of it around; without one the middle.
        float l = s.w * 0.25f, r = s.w * 0.75f, t = s.h * 0.25f, b = s.h * 0.75f;
        if (s.hasFocus) {
            l = (s.focus.tan[0] - s.tan[0]) / (s.tan[1] - s.tan[0]) * s.w;
            r = (s.focus.tan[1] - s.tan[0]) / (s.tan[1] - s.tan[0]) * s.w;
            t = (s.tan[2] - s.focus.tan[2]) / (s.tan[2] - s.tan[3]) * s.h;
            b = (s.tan[2] - s.focus.tan[3]) / (s.tan[2] - s.tan[3]) * s.h;
        }
        const float mx = (r - l) / 4, my = (b - t) / 4;
        h.x = (uint32_t)std::clamp(l - mx, 0.0f, (float)s.w);
        h.y = (uint32_t)std::clamp(t - my, 0.0f, (float)s.h);
        h.cw = (uint32_t)std::clamp(r + mx, 0.0f, (float)s.w) - h.x;
        h.ch = (uint32_t)std::clamp(b + my, 0.0f, (float)s.h) - h.y;
    } else {
        const Header& first = g.frames[0].h;
        h.x = first.x, h.y = first.y, h.cw = first.cw, h.ch = first.ch;
    }
    h.format = format;
    h.hasFocus = s.hasFocus;
    h.inserted = g.frames.size() == 1;
    memcpy(h.tan, s.tan, sizeof(h.tan));
    h.feather = s.feather;
    h.fraction = fraction;
    h.pose = s.pose;
    h.before = s.before;
    h.time = s.time;
    h.beforeTime = s.beforeTime;
    const D3D11_BOX box{h.x, h.y, 0, h.x + h.cw, h.y + h.ch, 1};
    g.failed = !Copy(c, s.colour.Get(), box, f) || (h.inserted && !Copy(c, target, box, f)) ||
               !CopyView(c, s.outer, h.outer, f) || (s.hasFocus && !CopyView(c, s.focus, h.focus, f));
    g.frames.push_back(std::move(f));
}

bool Step(ID3D11DeviceContext* c, bool& ok) {
    ok = false;
    if (!g.active) return false;
    if (!g.failed && g.frames.size() < kFrames) return false;
    if (!g.failed && ++g.settle <= kSettle) return false;
    if (!g.failed && !g.file.is_open()) {
        std::error_code ec;
        std::filesystem::create_directories(g.path.parent_path(), ec);
        g.file.open(g.path, std::ios::binary);
        const uint32_t n[2] = {(uint32_t)g.frames.size(), (uint32_t)sizeof(Header)};
        g.file.write(kMagic, sizeof(kMagic));
        g.file.write((const char*)n, sizeof(n));
    }
    if (!g.failed && g.file) {
        Frame& f = g.frames[g.frame];
        if (g.image == 0) g.file.write((const char*)&f.h, sizeof(f.h));
        ID3D11Texture2D* t = f.images[g.image].Get();
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(c->Map(t, 0, D3D11_MAP_READ, 0, &m))) {
            for (UINT y = 0; y < d.Height; ++y) g.file.write((const char*)m.pData + (size_t)y * m.RowPitch, (size_t)d.Width * 4);
            c->Unmap(t, 0);
        } else {
            g.failed = true;
        }
        f.images[g.image].Reset();
        if (++g.image == f.images.size()) {
            g.image = 0;
            ++g.frame;
        }
    }
    const bool bad = g.failed || !g.file;
    if (!bad && g.frame < g.frames.size()) return false;
    g.file.close();
    ok = !bad;
    g = State{};
    return true;
}

void Cancel() { g = State{}; }

}  // namespace qvfr::fgcapture
