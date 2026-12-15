// Frame generation 2x on the OpenVR path ([framegen] mode; framegen.h says what the modes do). The timing
// (framegen_pace.h), the two devices (framegen_share.h) and the picture (framegen_warp.h) are the OpenXR path's.
//
// While it runs, a thread of ours with a D3D11 device of its own calls IVRCompositor::WaitGetPoses and Submit in every
// refresh. SteamVR holds the GPU work of the device that submits until the frame sent is about to be shown, so the game's
// device, which no longer submits, can take more than a refresh per frame. The game's WaitGetPoses holds it to its pace and
// gives it the poses predicted for the refresh its frame is due in; its Submit hands the composed eyes over (a copy on the
// game's device). Every frame goes to SteamVR with the HMD pose it was drawn with (Submit_TextureWithPose), so SteamVR
// turns it to where the head is when it is shown.
//
// SteamVR copies every texture it gets (Submit, overlays) on the device of the first one in the VR session, so this is
// settled at the first texture after VR_Init (AMS2: its menu's overlay), as on OpenXR at the session's start: with frame generation on the presenter sends every frame
// until VR_Shutdown (when it goes off later, the game's frames as they are); with it off the game calls SteamVR itself
// and turning it on needs a restart of the game.
#pragma once

#include <openvr.h>  // 0.9.12

#include <cstdint>

namespace qvfr::framegen::ovr {

// Render thread. True: answered here; false: the call goes to SteamVR.
bool WaitGetPoses(vr::TrackedDevicePose_t* render, uint32_t nRender, vr::TrackedDevicePose_t* game, uint32_t nGame,
                  vr::EVRCompositorError& err);
// After the proxy's own changes to the poses (the benchmark's fixed head): the frame is sent with these.
void NotePoses(const vr::TrackedDevicePose_t* render, uint32_t nRender, const vr::TrackedDevicePose_t* game,
               uint32_t nGame);
bool Submit(vr::EVREye eye, const vr::Texture_t* tex, const vr::VRTextureBounds_t* bounds, vr::EVRCompositorError& err);
bool LastPoses(vr::TrackedDevicePose_t* render, uint32_t nRender, vr::TrackedDevicePose_t* game, uint32_t nGame,
               vr::EVRCompositorError& err);
bool Handoff();  // PostPresentHandoff: nothing to do while the presenter runs
// IVROverlay::SetOverlayTexture, of the game's overlays and of the mod's: SteamVR must not get a texture of the game's
// device either, so while the presenter runs the texture is copied and the presenter gives the copy to SteamVR in its
// next refresh. True: taken, `err` set; false: the call goes to SteamVR.
bool OverlayTexture(vr::IVROverlay* overlay, vr::VROverlayHandle_t h, const vr::Texture_t* tex, vr::EVROverlayError& err);
void Shutdown();  // VR_Shutdown, before the runtime's
void NotePath(bool openXr);  // VR_Init: on the OpenXR path everything goes to OpenComposite as it is

// For framegen.h's functions of both paths.
int FramesPerGameFrame();
void Totals(uint64_t& game, uint64_t& shown);
bool WantsInputs();
bool Active();  // the OpenVR path decides the state (framegen::Now)
int NowBlock();  // a framegen::Block

}  // namespace qvfr::framegen::ovr
