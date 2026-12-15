// Newer SteamVR interfaces (IVRSystem_026, IVRCompositor_029) obtained through VR_GetGenericInterface
// of the original openvr_api.dll 0.9.12. The implementation includes the 2.15.6 header in a separate namespace,
// so this header does not depend on any openvr.h.
#pragma once

#include <cstdint>
#include <mutex>

namespace qvfr::modern {

using GetGenericFn = void* (*)(const char* version, int* error);

void Init(GetGenericFn getGeneric);  // after a successful VR_Init; logs what is available
void Shutdown();
bool HasSystem();
bool HasCompositor();
float DisplayHz();               // HMD Prop_DisplayFrequency_Float (0 when unknown)

struct Gaze {
    bool ok = false;           // GetEyeTrackedFoveationCenter result
    float ndcL[2] = {};        // left eye NDC (x right, y up, relative to GetProjectionMatrix)
    float ndcR[2] = {};
    float degX = 0, degY = 0;  // gaze direction from the left eye in degrees (x right, y up)
};
bool ReadGaze(Gaze& out);      // false when the interface is not available

// One row of IVRCompositor_029::GetFrameTimings (fields as in Compositor_FrameTiming 2.15.6).
struct FrameTiming {
    uint32_t frameIndex;
    uint32_t numFramePresents, numMisPresented, numDroppedFrames, reprojectionFlags;
    double systemTimeS;
    float preSubmitGpuMs, postSubmitGpuMs, totalRenderGpuMs;
    float compositorRenderGpuMs, compositorRenderCpuMs, compositorIdleCpuMs;
    float clientFrameIntervalMs, presentCallCpuMs, waitForPresentCpuMs, submitFrameMs;
    float waitGetPosesCalledMs, newPosesReadyMs, newFrameReadyMs;
    float compositorUpdateStartMs, compositorUpdateEndMs, compositorRenderStartMs;
    uint32_t numVSyncsReadyForUse, numVSyncsToFirstView;
    float transferLatencyMs;
};
// The last n frames, oldest first; returns the number of filled rows.
uint32_t GetFrameTimings(FrameTiming* out, uint32_t n);

// For frame generation's presenter (framegen_vr.h). `poses`: TrackedDevicePose_t arrays (the same layout in 0.9.12 and
// 2.15.6). Matrices are 3 x 4, row-major, as HmdMatrix34_t.
int WaitPoses(void* render, uint32_t n);  // IVRCompositor_029::WaitGetPoses; its error
// SteamVR's compositor client crashes when two threads call it at once (Submit against GetCumulativeStats). Every call of
// the compositor here holds this lock but WaitPoses, which blocks for most of a refresh; the wrappers take it for the
// game's own calls while frame generation's presenter runs.
std::recursive_mutex& CompositorLock();
// Submit with the pose the image was drawn with (Submit_TextureWithPose) when `pose` is given; `bounds`: uMin, vMin, uMax,
// vMax or null. Its error.
int SubmitEye(int eye, void* d3d11Texture, int colourSpace, const float* bounds, const float* pose);
bool PredictPoses(int origin, float secondsToPhotons, void* poses, uint32_t n);
bool SinceVsync(double& seconds, uint64_t& frame);
float VsyncToPhotonsS();  // 0 when unknown
bool EyeToHead(int eye, float (&m)[12]);
bool ProjectionRaw(int eye, float& left, float& right, float& top, float& bottom);
int TrackingSpace();

struct Cumulative {
    uint32_t framePresents, droppedFrames, reprojectedFrames, frameSubmits, timedOut, loading;
    double sumAppGpuMs, sumAppCpuMs, sumCompositorGpuMs, sumCompositorCpuMs;
};
bool GetCumulative(Cumulative& out);

}  // namespace qvfr::modern
