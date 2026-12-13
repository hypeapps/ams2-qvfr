// The motion of the pixels themselves between two images, from the optical flow unit of NVIDIA's graphics cards (Turing
// and later, nvofapi64.dll of the driver). It runs beside the rest of the GPU. Frame generation's warp uses it where the
// game's motion vectors do not explain what is seen (framegen_warp.h).
//
// Only D3D11 and the standard library. Render thread only. Nothing is loaded or made before the first Run; one that fails
// turns the module off until Release.
#pragma once

#include <d3d11.h>

#include <cstdint>

namespace qvfr::fgflow {

constexpr uint32_t kGrid = 4;  // pixels per vector each way
constexpr DXGI_FORMAT kImageFormat = DXGI_FORMAT_R8_UNORM, kVectorFormat = DXGI_FORMAT_R16G16_SINT;
inline uint32_t Cells(uint32_t pixels) { return (pixels + kGrid - 1) / kGrid; }

using LogFn = void (*)(const char* line);
void SetLog(LogFn fn);

// Asks for the vectors from `image` to the place of the same content in `reference` (both w x h, kImageFormat) in
// `vectors` (Cells(w) x Cells(h), kVectorFormat, 1/32 pixel). All three with shader and render target binding. The unit
// works on its own; a draw that reads the vectors waits for it. False: there are none.
bool Run(ID3D11DeviceContext* c, ID3D11Texture2D* image, ID3D11Texture2D* reference, ID3D11Texture2D* vectors, uint32_t w,
         uint32_t h);
bool Off();      // a Run failed since the last Release
void Release();  // before a texture given to Run goes, device change, shutdown

}  // namespace qvfr::fgflow
