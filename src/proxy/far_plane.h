// The game's far plane, for whoever needs its depth in metres (frame generation inputs, FSR).
//
// The game's depth at the TAA is distance / far, and its camera velocity pass, drawn before the TAA in the same view,
// holds that far in its first constants (cameraParams: near, far). It changes with the game's camera (another one shows
// for about a second as a session loads), so each frame's is copied on the GPU into a constant buffer of ours; the CPU
// reads it now and then for the log, without waiting.
//
// Render thread. Nothing is copied or kept while nobody asks (Request). The functions guard themselves.
#pragma once

#include <d3d11.h>

#include <cstdint>

namespace qvfr::farplane {

// Metres: the far plane on the track, to use while the game's is not found.
constexpr float kTrackFar = 20000.0f;
// Below this the constants are not a camera's (shaders/dlaa.hlsl CSFsrDepth has the same limit).
constexpr float kMinFar = 100.0f;

// Who needs it, one bit each. The last one that goes releases everything.
enum User : uint32_t { kFramegen = 1, kFsr = 2, kTest = 4 };
void Request(User who, bool on);
bool Wanted();

// Frame start, after the Requests. `device`: gpu::Generation of `c`; another one drops the buffers.
void OnFrameStart(ID3D11DeviceContext* c, uint32_t device);
// From the draw hooks (sun_fx.cpp in quad views, for outer L; dlaa.cpp in stereo) before a draw of at most 6 vertices or
// indices while Wanted: the frame's first camera velocity pass is copied, other draws are left alone.
void OnDraw(ID3D11DeviceContext* c);
// A 16-byte constant buffer with the far plane in its second float; null until a camera velocity pass was seen.
ID3D11Buffer* Buffer();
// As the CPU last read it; 0: not yet.
float Metres();

}  // namespace qvfr::farplane
