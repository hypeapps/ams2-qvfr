// AMD FSR upscaling (FSR 4 where AMD's runtime offers it on this GPU, else FSR 3.1) for the game's D3D11 renderer, as
// DLAA's second backend (dlaa.cpp, [dlaa] upscaler). AMD's runtime works on D3D12 only, so this side owns a D3D12 device
// on the game's adapter (d3d12_bridge.h): a view's inputs and output are textures both devices share and a shared fence
// orders the work on the GPU without the CPU waiting.
// The runtime is AMD's signed amd_fidelityfx_loader_dx12.dll and amd_fidelityfx_upscaler_dx12.dll, loaded at run time
// (nothing of them linked) and checked to be signed by AMD; the provider is the one AMD's version query offers on this
// GPU. Built only with the FSR SDK headers in third_party (QVFR_HAVE_FSR); elsewhere every call answers that it is
// unavailable.
//
// Ported from Sim-QVFR (src/engine/fsr_upscale.h and .cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#pragma once

#include <dxgiformat.h>

#include <string>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct IUnknown;

namespace qvfr::fsr {

bool Built();
// The PCI vendor id of `device`'s adapter; 0 when not known.
unsigned AdapterVendor(ID3D11Device* device);
inline constexpr unsigned kVendorAmd = 0x1002, kVendorNvidia = 0x10de, kVendorIntel = 0x8086;

// Which of the runtime's providers: the newest it offers on this GPU (FSR 4 on the GPUs it supports, else 3.1), or the
// newest FSR 3.x even where 4 is offered.
enum class Provider { Newest = 0, Fsr3 = 3 };

// A D3D12 device on `device`'s adapter, the shared fences, and AMD's runtime loaded: both DLLs from `dllFolder`, else
// from the game's exe folder. False with the reason in `why`. Once per session; a second call answers as the first did
// (Shutdown() forgets).
bool Start(ID3D11Device* device, const std::wstring& dllFolder, Provider provider, std::string& why);
// The providers the runtime offers on this GPU, as it names them ("FSR 4.1.2, FSR 3.1.5, ..."), and the one a context
// was made with (empty until one was).
std::string Providers();
std::string ProviderInUse();

struct View;
struct CreateInfo {
    unsigned width = 0, height = 0;              // render size
    unsigned outWidth = 0, outHeight = 0;        // output size (the same: FSR's native AA)
    DXGI_FORMAT colour = DXGI_FORMAT_UNKNOWN;    // typed
    DXGI_FORMAT output = DXGI_FORMAT_UNKNOWN;    // typed, written as a UAV
    bool autoExposure = false;                   // else a 1 x 1 exposure texture (Textures::exposure)
    bool mvJittered = false;                     // the motion vectors include the jitter
};
// A view's FSR context and its shared textures. Depth is reversed with an infinite far plane (near / view depth).
// Null with the runtime's or Direct3D's result in `result`.
View* Create(const CreateInfo& info, unsigned& result);

// The view's textures on the game's device. D3D11 copies or draws the inputs and reads the output.
struct Textures {
    ID3D11Texture2D* colour = nullptr;    // the colour at the render size
    ID3D11Texture2D* depth = nullptr;     // R32F, render size, made a UAV on D3D11 too
    ID3D11Texture2D* vectors = nullptr;   // RG16F, render size
    ID3D11Texture2D* exposure = nullptr;  // R32F 1 x 1 (null with auto exposure)
    ID3D11Texture2D* output = nullptr;    // the output size
};
Textures TexturesOf(View* view);

struct Evaluation {
    unsigned width = 0, height = 0;          // this frame's render size (at most the context's)
    float jitterX = 0, jitterY = 0;          // in render pixels, as handed to DLSS
    float mvScaleX = 1, mvScaleY = 1;        // the vectors times this: pixels to where the texel was
    bool reset = false;                      // no history (the first frame, a cut)
    float cameraNear = 0.015f, cameraFar = 1e6f;  // metres
    float fovY = 1.5f;                       // radians, the view's vertical field of view
    float frameMs = 11.1f;                   // since the last frame
    float sharpness = 0;                     // 0: no sharpening pass
};
// The inputs as D3D11 has drawn them on `context` up to this call go through FSR; what `context` does after this call
// sees the output. Nothing waits on the CPU. False with the result in `result` (the output then is not to be used).
bool Evaluate(ID3D11DeviceContext* context, View* view, const Evaluation& e, unsigned& result);
// Evaluate()'s `result` when nothing was submitted because the GPU has kBacklog evaluations of ours still to do.
inline constexpr unsigned kBehind = 0x46535201;
inline constexpr unsigned kBacklog = 24;  // six frames of four views

// The view is given up: nothing waits. Its context and textures, and `keep` (the caller's own Direct3D 11 objects on
// those textures), are destroyed by a later Collect(), once both devices are through everything queued that touches
// them.
void Release(ID3D11DeviceContext* context, View* view, IUnknown* const* keep = nullptr, unsigned count = 0);
// Once a frame, between frames: destroys the released views whose work the GPU has finished.
void Collect();
unsigned PendingReleases();

// Our Direct3D 12 device is lost: no evaluation succeeds until Shutdown() and a new Start().
bool DeviceLost();
// The GPU time of `view`'s evaluations since the last call, in ms each on average (0: none measured yet).
double TakeGpuMs(View* view);

// The session's end, on the thread of the game's immediate `context`: both devices given a bounded time to finish,
// every view destroyed, the runtime's DLLs left loaded, the D3D12 device released.
void Shutdown(ID3D11DeviceContext* context);

}  // namespace qvfr::fsr
