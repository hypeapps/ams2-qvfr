// Frame logic: SteamVR timings to CSV, benchmark (hotkey, constant head pose), Submit analysis, gaze reading.
// Called from the IVRCompositor and IVRSystem wrappers (wrappers.cpp).
#pragma once

#include <openvr.h>  // 0.9.12

#include <cstdint>
#include <string>

namespace qvfr::frame {

// The eye-to-head transforms as the game gets them (it asks every frame). Not asked once at the start: before the first
// frames of the OpenXR session OpenComposite answers without a rotation on every headset.
void NoteEyeToHead(vr::EVREye eye, const vr::HmdMatrix34_t& m);
// Both eyes look the same way, by the last transforms noted. False on headsets with angled displays and until both
// eyes are known.
bool EyesParallel();
void NoteSystem(vr::IVRSystem* real);  // after VR_Init: the backend's IVRSystem (eye frusta for the OpenXR gaze)
void OnWaitGetPosesBegin();
void OnWaitGetPosesEnd(vr::IVRCompositor* real, vr::TrackedDevicePose_t* render, uint32_t nRender,
                       vr::TrackedDevicePose_t* game, uint32_t nGame, vr::EVRCompositorError err, double blockMs);
// Benchmark with a constant pose: also replaces the HMD pose (index 0) in these calls.
void FilterLastPoses(vr::TrackedDevicePose_t* render, uint32_t nRender, vr::TrackedDevicePose_t* game, uint32_t nGame);
void FilterDevicePoses(vr::ETrackingUniverseOrigin origin, vr::TrackedDevicePose_t* poses, uint32_t n);
void OnSetTrackingSpace(vr::ETrackingUniverseOrigin origin);
// The frame's first eye group begins (quad::SetGroupsSink): a gaze that was looked up on a thread of its own since
// WaitGetPoses returned places the focus window again.
void OnEyeGroups();

void OnSubmit(vr::EVREye eye, const vr::Texture_t* tex, const vr::VRTextureBounds_t* bounds, vr::EVRSubmitFlags flags,
              vr::EVRCompositorError err, double durMs);

void NoteRecommendedSize(uint32_t realW, uint32_t realH, uint32_t returnedW, uint32_t returnedH);
std::string TextureInfo(void* handle, int type);  // D3D11 texture description for the log (size, format, samples)
void OnShutdown();

// Running totals for the settings panel (render thread; never reset): frames with a GPU frame span (gpu.h) and its sum,
// the proxy's frame intervals (WaitGetPoses entry to the next) and their sum, and the game's render thread CPU time
// per frame (WaitGetPoses exit to the last Submit) and its sum.
struct Totals {
    uint64_t gpuFrames = 0;
    double gpuMs = 0;
    uint64_t intervals = 0;
    double intervalMs = 0;
    uint64_t cpuFrames = 0;
    double cpuMs = 0;
};
Totals LiveTotals();

// Any thread, no lock: milliseconds since the benchmark recording started, -1 when none runs; `run` counts the
// recordings of the session.
double RecordingMs(uint32_t* run);

}  // namespace qvfr::frame
