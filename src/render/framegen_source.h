// The game's side of the frame generation inputs (framegen_inputs.h): finds each quad view's motion vectors and depth at
// its TAA resolve, the jitter, the far plane and the camera's jumps, and hands them to the module.
//
// With DLSS or FSR the textures come from DLAA's evaluation (with MVR the focus views' vectors are outer's there,
// mvr_motion.h); with the game's own TAA from what its resolve draw has bound. With MSAA the game draws no vectors: the
// module then has nothing, and the log says so once.
//
// The far plane behind the depth comes from far_plane.h.
//
// Off (nobody asks): one flag per call here, and the D3D11 draw hook does not come here at all.
// [debug] framegen_inputs=1 asks for the inputs without a user, for tests: the shot key then also saves them as images
// and checks them against the game's images (framegen_check.h).
#pragma once

#include <d3d11.h>

#include <cstdint>

namespace qvfr::fgsource {

// Render thread unless said otherwise. The functions guard themselves.
// WaitGetPoses entry, after dlaa::OnFrameStart. `generatorWants`: the entry's frame generator asks for the inputs.
void OnFrameStart(bool generatorWants);
void SetGroup(int group);      // the quad view being drawn: 0 outer L, 1 outer R, 2 focus L, 3 focus R, -1 none
void OnSubmit();               // before the frame's last Submit: the frame is complete
// DLAA's inputs of a view (single typed textures; the vectors DLSS or FSR gets), inside its own context state.
void OnDlaaView(ID3D11DeviceContext* c, int group, ID3D11Resource* motion, ID3D11Resource* depth,
                ID3D11Resource* colour, uint32_t w, uint32_t h);
// Any thread: the camera the engine's TAA resolve of view slot `slot` is recorded with.
void NoteCamera(const void* camera, int slot);
// The engine hooks behind NoteCamera and the jitter are needed also without DLAA.
bool NeedsEngineHooks();
// A shot starts in this frame: up to `max` image names from `base` on; returns how many.
int PrepareShot(const char** names, int base, int max);
void LogStats(bool totals);
void Shutdown();

}  // namespace qvfr::fgsource
