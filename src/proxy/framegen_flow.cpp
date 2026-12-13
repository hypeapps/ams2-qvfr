// NVIDIA's optical flow unit: see framegen_flow.h.
#include "framegen_flow.h"

#include <wrl/client.h>

#include <cstdarg>
#include <cstdio>
#include <vector>

#include "nvOpticalFlowD3D11.h"

namespace qvfr::fgflow {

namespace {

using Microsoft::WRL::ComPtr;

struct Buffer {
    ComPtr<ID3D11Texture2D> tex;
    NvOFGPUBufferHandle handle = nullptr;
};
struct State {
    NV_OF_D3D11_API_FUNCTION_LIST api{};
    NvOFHandle session = nullptr;
    ID3D11DeviceContext* context = nullptr;  // compared only
    uint32_t w = 0, h = 0;
    std::vector<Buffer> buffers;
    bool off = false;
};
State g;
LogFn g_log = nullptr;

void Say(const char* fmt, ...) {
    if (!g_log) return;
    char buf[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(buf, sizeof(buf), fmt, a);
    va_end(a);
    g_log(buf);
}

bool Ok(const char* what, NV_OF_STATUS s) {
    if (s == NV_OF_SUCCESS) return true;
    char why[256] = {};
    uint32_t n = sizeof(why);
    if (g.session && g.api.nvOFGetLastError) g.api.nvOFGetLastError(g.session, why, &n);
    Say("Frame generation: no optical flow: %s failed (%d) %s", what, (int)s, why);
    g.off = true;
    return false;
}

void Close() {
    if (g.session) {
        for (const Buffer& b : g.buffers) g.api.nvOFUnregisterResourceD3D11(b.handle);
        g.api.nvOFDestroy(g.session);
    }
    g.buffers.clear();
    g.session = nullptr;
    g.context = nullptr;
    g.w = g.h = 0;
}

bool Open(ID3D11DeviceContext* c, uint32_t w, uint32_t h) {
    if (g.session && g.context == c && g.w == w && g.h == h) return true;
    Close();
    if (!g.api.nvCreateOpticalFlowD3D11) {
        // The driver's, kept loaded.
        const HMODULE dll = LoadLibraryExW(L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto create =
            dll ? reinterpret_cast<decltype(&NvOFAPICreateInstanceD3D11)>(GetProcAddress(dll, "NvOFAPICreateInstanceD3D11"))
                : nullptr;
        if (!create) {
            Say("Frame generation: no optical flow: it needs an NVIDIA graphics card (no nvofapi64.dll)");
            g.off = true;
            return false;
        }
        if (!Ok("its start", create(NV_OF_API_VERSION, &g.api))) {
            g.api = {};
            return false;
        }
    }
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    if (!Ok("the session", g.api.nvCreateOpticalFlowD3D11(dev.Get(), c, &g.session))) {
        g.session = nullptr;
        return false;
    }
    NV_OF_INIT_PARAMS p{};
    p.width = w;
    p.height = h;
    p.outGridSize = NV_OF_OUTPUT_VECTOR_GRID_SIZE_4;
    p.hintGridSize = NV_OF_HINT_VECTOR_GRID_SIZE_UNDEFINED;
    p.mode = NV_OF_MODE_OPTICALFLOW;
    p.perfLevel = NV_OF_PERF_LEVEL_FAST;
    p.inputBufferFormat = NV_OF_BUFFER_FORMAT_GRAYSCALE8;
    if (!Ok("its settings", g.api.nvOFInit(g.session, &p))) return false;
    g.context = c;
    g.w = w;
    g.h = h;
    Say("Frame generation: optical flow at %u x %u, a vector per %u x %u pixels", w, h, kGrid, kGrid);
    return true;
}

NvOFGPUBufferHandle HandleOf(ID3D11Texture2D* t) {
    for (const Buffer& b : g.buffers)
        if (b.tex.Get() == t) return b.handle;
    Buffer b;
    b.tex = t;
    if (!Ok("a texture", g.api.nvOFRegisterResourceD3D11(g.session, t, &b.handle))) return nullptr;
    g.buffers.push_back(b);
    return b.handle;
}

}  // namespace

void SetLog(LogFn fn) { g_log = fn; }

bool Run(ID3D11DeviceContext* c, ID3D11Texture2D* image, ID3D11Texture2D* reference, ID3D11Texture2D* vectors, uint32_t w,
         uint32_t h) {
    if (g.off || !c || !image || !reference || !vectors || !Open(c, w, h)) return false;
    NV_OF_EXECUTE_INPUT_PARAMS in{};
    NV_OF_EXECUTE_OUTPUT_PARAMS out{};
    in.inputFrame = HandleOf(image);
    in.referenceFrame = HandleOf(reference);
    in.disableTemporalHints = NV_OF_TRUE;  // the eyes take turns in one session
    out.outputBuffer = HandleOf(vectors);
    return in.inputFrame && in.referenceFrame && out.outputBuffer && Ok("a run", g.api.nvOFExecute(g.session, &in, &out));
}

bool Off() { return g.off; }

void Release() {
    Close();
    g.off = false;
}

}  // namespace qvfr::fgflow
