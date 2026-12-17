// The render library's entry points (qvfr_render): what an entry (the proxy) calls
// at the start and end of a VR session and around each frame, in the order the modules need. The modules' status,
// switches and settings stay in their own headers (quad.h, dlaa.h, nr.h, framegen_inputs.h, ...). Render thread.
#pragma once

#include "quad.h"

namespace qvfr::render {

// VR_Init, after the backend: the modules the settings turn on put their engine hooks in (D3D11 hooks follow at the
// first eye image or OnDevice). `composer`: the entry's composition of the eyes (without `draw`: the entry's runtime
// composes, quad::TakeViews). Returns whether quad views' engine hooks and builder patch went in, and why not.
quad::InstallResult Install(const quad::Composer& composer);
// VR_Shutdown: the modules' hooks off and their objects released. gpu::Release comes later, after the entry's own users
// of the device.
void Shutdown();

// The frame's start (WaitGetPoses entry). `generatorWants`: the entry's frame generator asks for the inputs
// (framegen_inputs.h); `in`: what the entry knows of the frame.
void BeginFrame(bool generatorWants, const quad::FrameInputs& in);
// The game's image of eye 0 (left) or 1 (right) at its Submit, before PrepareEye: `tex` its handle, `d3d11` when it is a
// D3D11 texture. The first one gives the D3D11 device.
void OnEyeImage(int eye, bool d3d11, void* tex);
// For an entry without eye images (its runtime composes): the game's ID3D11Device (no reference taken over); null: the
// entry's session ended, the objects made with the device go. The first device is taken at the frame start after the
// eye groups first write an eye target (quad::WatchEyeOutputs), as the first eye image gives it.
void OnDevice(void* device);
// What the compositor gets instead of the game's D3D11 texture `tex` (null when it is not one): the composed eye or
// outer alone; null: `tex` unchanged. `fullBounds`: no texture bounds, or bounds of the whole texture.
inline void* PrepareEye(int eye, void* tex, bool fullBounds) { return quad::PrepareSubmit(eye, tex, fullBounds); }
// After the right eye's PrepareEye, before its real Submit: the frame is complete.
void EndFrame();
// For an entry whose frame generator reads the frame's inputs before EndFrame comes (the Sim-QVFR mod ends its frame at
// the next xrLocateViews, the core reads in xrEndFrame): the frame's generation inputs completed now; EndFrame then
// leaves them as they are.
void SubmitInputs();
// After the real Submit of the eye.
void AfterEye(int eye);

}  // namespace qvfr::render
