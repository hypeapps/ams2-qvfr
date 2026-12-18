// qvfr_fsr_check: the proxy's AMD FSR backend (src/proxy/fsr.h, d3d12_bridge.h) without the game. A D3D11 device on
// the first hardware adapter, AMS2's TAA formats (R11G11B10_FLOAT colour and output, R32 depth, RG16F motion vectors),
// a jittered test pattern, and FSR run on our D3D12 device through the shared textures for each quad view size. Prints
// the runtime's providers, the one in use, FSR's GPU time per evaluation and whether the output matches the input's
// brightness (no black or NaN output).
//
// Usage: qvfr_fsr_check [dll folder] [--fsr3] [--frames N] [--scale S]
//   dll folder: where amd_fidelityfx_*_dx12.dll are (default: proxy\qvfr beside this exe)
//   --fsr3: FSR 3.x even where the runtime offers FSR 4; --scale: render size / output size (default 1, native AA)
#include <windows.h>

#include <d3d11_4.h>
#include <DirectXPackedVector.h>
#include <dxgi.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "fsr.h"

namespace qvfr {

void Log(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    std::printf("  [log] ");
    std::vprintf(fmt, a);
    std::printf("\n");
    va_end(a);
}

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::string RuntimeDirName() { return "x64\\qvfr"; }

std::filesystem::path FsrSpareDir() { return {}; }

namespace sysinfo {
std::string HashFile(const std::filesystem::path&, const wchar_t*) { return {}; }  // only for a spare folder
}  // namespace sysinfo

}  // namespace qvfr

namespace {

using namespace qvfr;
using DirectX::PackedVector::XMFLOAT3PK;

template <class T>
void SafeRelease(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

ID3D11Texture2D* MakeTex(ID3D11Device* d, UINT w, UINT h, DXGI_FORMAT f, UINT bind, D3D11_USAGE usage = D3D11_USAGE_DEFAULT,
                         UINT cpu = 0) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = td.ArraySize = 1;
    td.Format = f;
    td.SampleDesc.Count = 1;
    td.Usage = usage;
    td.BindFlags = bind;
    td.CPUAccessFlags = cpu;
    ID3D11Texture2D* t = nullptr;
    if (FAILED(d->CreateTexture2D(&td, nullptr, &t))) return nullptr;
    return t;
}

// The test scene's HDR radiance at a point (pixels of the output grid): stripes and a disc, in the game's range.
float Scene(double x, double y, double ow, double oh) {
    const double stripes = 0.5 + 0.5 * std::sin(x * 0.9 + y * 0.35);
    const double dx = x - ow * 0.5, dy = y - oh * 0.5;
    const double disc = dx * dx + dy * dy < (oh * 0.2) * (oh * 0.2) ? 2.0 : 0.0;
    return (float)(50.0 + 300.0 * stripes + 400.0 * disc);
}

double Halton(int i, int b) {
    double f = 1, r = 0;
    for (; i > 0; i /= b) {
        f /= b;
        r += f * (i % b);
    }
    return r;
}

struct Result {
    bool ok = false;
    double gpuMs = 0, inMean = 0, outMean = 0;
    unsigned bad = 0;  // NaN or infinite output pixels
};

Result Run(ID3D11Device* dev, ID3D11DeviceContext* ctx, UINT ow, UINT oh, double scale, int frames) {
    Result res;
    const UINT w = (UINT)std::lround(ow * scale), h = (UINT)std::lround(oh * scale);
    fsr::CreateInfo ci;
    ci.width = w, ci.height = h, ci.outWidth = ow, ci.outHeight = oh;
    ci.colour = ci.output = DXGI_FORMAT_R11G11B10_FLOAT;
    unsigned result = 0;
    fsr::View* v = fsr::Create(ci, result);
    if (!v) {
        std::printf("  FSR view %ux%u -> %ux%u failed: 0x%08X\n", w, h, ow, oh, result);
        return res;
    }
    const fsr::Textures t = fsr::TexturesOf(v);
    ID3D11Texture2D* staging = MakeTex(dev, ow, oh, DXGI_FORMAT_R11G11B10_FLOAT, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    std::vector<uint32_t> colour(w * h);
    std::vector<float> depth(w * h, 0.01f);   // reversed: near / view z
    std::vector<uint32_t> vectors(w * h, 0);  // a static scene
    ctx->UpdateSubresource(t.depth, 0, nullptr, depth.data(), w * 4, 0);
    ctx->UpdateSubresource(t.vectors, 0, nullptr, vectors.data(), w * 4, 0);
    double inSum = 0;
    double msSum = 0;
    int msCount = 0;
    for (int i = 0; i < frames; ++i) {
        // The jitter in render pixels (DLSS's convention, as the proxy hands it): the pattern sampled at the
        // pixel centre plus the jitter.
        const float jx = (float)(Halton(i % 8 + 1, 2) - 0.5), jy = (float)(Halton(i % 8 + 1, 3) - 0.5);
        inSum = 0;
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x) {
                const double sx = (x + 0.5 - jx) / scale, sy = (y + 0.5 - jy) / scale;
                const float c = Scene(sx, sy, ow, oh);
                inSum += c;
                XMFLOAT3PK pk;
                DirectX::PackedVector::XMStoreFloat3PK(&pk, DirectX::XMVectorSet(c, c * 0.9f, c * 0.8f, 0));
                colour[y * w + x] = pk.v;
            }
        ctx->UpdateSubresource(t.colour, 0, nullptr, colour.data(), w * 4, 0);
        fsr::Evaluation e;
        e.width = w, e.height = h;
        e.jitterX = jx, e.jitterY = jy;
        e.mvScaleX = -(float)w, e.mvScaleY = -(float)h;
        e.reset = i == 0;
        e.fovY = 1.55f;
        if (!fsr::Evaluate(ctx, v, e, result)) {
            std::printf("  FSR evaluation %d failed: 0x%08X%s\n", i, result, result == fsr::kBehind ? " (behind)" : "");
            fsr::Release(ctx, v);
            SafeRelease(staging);
            return res;
        }
        fsr::Collect();
        if (i >= frames / 2) {
            const double ms = fsr::TakeGpuMs(v);
            if (ms > 0) msSum += ms, ++msCount;
        }
    }
    ctx->CopyResource(staging, t.output);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
        double sum = 0;
        for (UINT y = 0; y < oh; ++y) {
            const uint32_t* row = (const uint32_t*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch);
            for (UINT x = 0; x < ow; ++x) {
                XMFLOAT3PK pk(row[x]);
                const DirectX::XMVECTOR c = DirectX::PackedVector::XMLoadFloat3PK(&pk);
                const float r = DirectX::XMVectorGetX(c);
                if (!std::isfinite(r)) ++res.bad;
                else sum += r;
            }
        }
        ctx->Unmap(staging, 0);
        res.outMean = sum / ((double)ow * oh);
    }
    res.inMean = inSum / ((double)w * h);
    res.gpuMs = msCount ? msSum / msCount : 0;
    res.ok = true;
    fsr::Release(ctx, v);
    SafeRelease(staging);
    return res;
}

}  // namespace

int main(int argc, char** argv) {
    std::wstring folder;
    bool fsr3 = false;
    int frames = 240;
    double scale = 1.0;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--fsr3")) fsr3 = true;
        else if (!std::strcmp(argv[i], "--frames") && i + 1 < argc) frames = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--scale") && i + 1 < argc) scale = std::atof(argv[++i]);
        else {
            const std::string a = argv[i];
            folder.assign(a.begin(), a.end());
        }
    }
    if (folder.empty()) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        folder = (std::filesystem::path(exe).parent_path() / L"proxy" / L"qvfr").wstring();
    }
    if (frames < 16) frames = 16;
    if (scale < 0.33 || scale > 1.0) scale = 1.0;

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr,
                                 &ctx))) {
        std::printf("FAIL: no D3D11 device\n");
        return 1;
    }
    std::printf("GPU vendor 0x%04X; AMD's runtime from %s\n", fsr::AdapterVendor(dev), Narrow(folder).c_str());
    std::string why;
    if (!fsr::Start(dev, folder, fsr3 ? fsr::Provider::Fsr3 : fsr::Provider::Newest, why)) {
        std::printf("FAIL: FSR did not start: %s\n", why.c_str());
        return 1;
    }
    std::printf("Providers on this GPU: %s\n", fsr::Providers().c_str());
    // The quad views' output sizes of the user's headset (outer 2284 x 1834, focus 1713 x 1375) and a small one.
    const UINT sizes[][2] = {{2284, 1834}, {1713, 1375}, {640, 480}};
    bool pass = true;
    for (const auto& s : sizes) {
        const Result r = Run(dev, ctx, s[0], s[1], scale, frames);
        if (!r.ok) {
            pass = false;
            continue;
        }
        const double ratio = r.inMean > 0 ? r.outMean / r.inMean : 0;
        const bool good = r.bad == 0 && ratio > 0.9 && ratio < 1.1;
        pass &= good;
        std::printf("%s %ux%u (render scale %.2f, %s): GPU %.3f ms per evaluation, mean in %.1f out %.1f (x%.3f), "
                    "non-finite %u\n",
                    good ? "OK  " : "BAD ", s[0], s[1], scale, fsr::ProviderInUse().c_str(), r.gpuMs, r.inMean, r.outMean,
                    ratio, r.bad);
    }
    fsr::Shutdown(ctx);
    ctx->Release();
    dev->Release();
    std::printf("%s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
