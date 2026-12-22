// The performance overlay ([fps_hud]): head locked below the line of sight. A top bar with the frame rate, its average,
// the dropped frames and the clock, then a GPU and a CPU column with the frame times, a graph of the last frames each,
// the load, video memory and memory, and the cost of DLSS and DLSS5 (perf_data.h). The worker of perf.h draws the
// picture and publishes it here; two ways show it: our OpenXR API layer's quad layer in VIEW space (path=openxr with
// openxr_layer=1), otherwise an IVROverlay relative to the headset (fps_hud_vr.cpp).
// Independent of the game's eye textures, TAA/DLAA and quad view sizes.
#pragma once
#include <d3d11.h>
#include <openxr/openxr.h>
#ifndef XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D11
#endif
#include <openxr/openxr_platform.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "fps_hud_data.h"
#include "perf_data.h"

namespace qvfr::hud {

// The frame thread publishes live settings; the worker and the presenters read a consistent snapshot.
void Configure(const Settings& s);
void PollHotkey();  // [fps_hud] modifier + key, edge triggered
Settings Current();
void SetEnabled(bool on);  // shown or hidden now, like the hotkey (the settings panel)
// A short notice (the test scenario of [debug] test_key) shown for `ms`, also while the overlay is off: the picture is
// only the notice then. Any thread.
void ShowNotice(const std::wstring& text, double ms = 3000);
// Current() with `enabled` also while a notice is shown: what the worker and the presenters go by.
Settings Shown();

inline constexpr uint32_t kWidth = 880, kMaxHeight = 420, kCompactHeight = 60;
inline constexpr uint32_t kGraphFrames = 30;  // frames in each graph (capsules 8 px wide, every 13 px)
inline constexpr uint32_t kAlpha = 0xcc;  // the picture's opacity: 80%, as fpsVR's
// RGBA8 straight alpha, width x height (width <= kWidth: narrower for the minimal overlay; height <= kMaxHeight); empty
// when GDI failed. Any one thread at a time.
std::vector<uint32_t> Render(const perf::Snapshot& value, const Settings& settings, uint32_t& width, uint32_t& height);

// The newest picture for the presenters (any thread).
struct Picture {
    std::vector<uint32_t> rgba;
    uint32_t width = 0, height = 0;
    uint64_t serial = 0;
    bool Valid() const {
        return width && height && width <= kWidth && height <= kMaxHeight && rgba.size() == (size_t)width * height;
    }
};
void Publish(std::vector<uint32_t> rgba, uint32_t width, uint32_t height);
void ClearPicture();
std::shared_ptr<const Picture> Latest();

// The width in metres of a kWidth picture (as wide as fpsVR's at kDistanceM, and at every distance as wide in the view);
// narrower pictures in proportion.
inline float QuadWidthM(const Settings& s, uint32_t width = kWidth) {
    return 0.20f * s.scale * (s.distanceM / kDistanceM) * width / kWidth;
}

// Gaze fade (render thread, every frame): the gaze as degrees right and up from straight ahead (ok = false: none); the
// opacity it gives the overlay, 1 or kFadedOpacity, eased over 0.2 s. Without [fps_hud] gaze_fade or a gaze: 1.
void UpdateGaze(bool ok, float degX, float degY, double nowMs);
float Opacity();

// The OpenXR way runs this session (its swapchain works): the IVROverlay way stays off.
bool XrPresenting();

// IVROverlay way (fps_hud_vr.cpp): every Submit of the right eye, and VR_Shutdown (before gpu::Release).
void OnSubmitVr();
void ShutdownVr();

struct Dispatch {
    PFN_xrEnumerateSwapchainFormats formats = nullptr;
    PFN_xrCreateSwapchain create = nullptr;
    PFN_xrDestroySwapchain destroy = nullptr;
    PFN_xrEnumerateSwapchainImages images = nullptr;
    PFN_xrAcquireSwapchainImage acquire = nullptr;
    PFN_xrWaitSwapchainImage wait = nullptr;
    PFN_xrReleaseSwapchainImage release = nullptr;
    bool Complete() const { return formats && create && destroy && images && acquire && wait && release; }
};

// All calls serialized by the existing OpenXR layer mutex. It owns the session and VIEW space;
// this class owns only its small swapchain and its device/context references.
class Overlay {
    Dispatch api_;
    XrSession session_ = XR_NULL_HANDLE;
    XrSpace space_ = XR_NULL_HANDLE;
    XrSwapchain swapchain_ = XR_NULL_HANDLE;
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    std::vector<XrSwapchainImageD3D11KHR> images_;
    uint32_t maxLayers_ = 0, acquiredIndex_ = 0;
    bool acquired_ = false, ready_ = false, failed_ = false, logged_ = false;
    uint64_t paintedSerial_ = 0;
    uint32_t paintedWidth_ = 0, paintedHeight_ = 0;
    float paintedOpacity_ = 1;
    std::vector<uint32_t> faded_;  // the picture with its alpha scaled by the opacity
    bool Create();
    bool Paint(const Picture& picture, float opacity);
public:
    void Start(XrSession session, XrSpace viewSpace, ID3D11Device* device, uint32_t maxLayers, const Dispatch& api);
    void Stop();
    void Disable(const char* reason);
    bool Prepare(const XrFrameEndInfo* input, XrFrameEndInfo& output,
                 XrCompositionLayerQuad& quad, std::vector<const XrCompositionLayerBaseHeader*>& layers,
                 bool shouldRender);
    void Ended(XrResult result, bool added);
};

}  // namespace qvfr::hud
