// Frame generation 2x on the OpenXR path ([framegen] mode): the game at half the headset's refresh, the OpenXR layer
// (xr_layer.cpp) filling every other display slot. The state machine: framegen_pacer.h.
//   2x      the inserted frame is the game's last one moved on along its motion vectors (framegen_warp.h) to the slot's
//           display time. It goes out with that frame's poses: the runtime turns it with the head. The layers of other
//           kinds (the game's HUD, the performance overlay) are shown again as they are.
//   auto    2x only while the game cannot hold the full refresh (framegen_auto.h), else nothing is inserted.
//   repeat  developers: pacing only, the inserted frame is the last one again.
//
// The generated eyes are drawn into the next images of OpenComposite's own eye swapchains, so format, size, rectangle
// and colour space are those of the game's frames and no swapchain is added. They are drawn inside the game's xrWaitFrame:
// the composed eyes (compose.h) they are made from stay until the game's next Submit, and xrEndFrame shows a
// swapchain's most recently released image. Only the layer structures are copied, since OpenComposite rewrites them.
//
// 2x starts once the vectors arrive and stops when they stay away (a menu, loading, MSAA), so the game then runs at its
// own rate. A single frame without them (a camera jump) is shown again.
//
// The layer calls these from its hooks; with mode=off every call of the game goes to the runtime unchanged.
#pragma once

#include <openxr/openxr.h>

#include <cstdint>

namespace qvfr::framegen {

struct Api {
    PFN_xrWaitFrame wait = nullptr;
    PFN_xrBeginFrame begin = nullptr;
    PFN_xrEndFrame end = nullptr;
    PFN_xrEnumerateSwapchainImages images = nullptr;
    PFN_xrAcquireSwapchainImage acquire = nullptr;
    PFN_xrWaitSwapchainImage waitImage = nullptr;
    PFN_xrReleaseSwapchainImage release = nullptr;
};

// Why the game runs at its own rate (None: 2x is on).
enum class Block {
    None,
    Off,          // [framegen] mode=off
    VectorXr,     // VectorXR's layer is in the process (its own frame generation)
    SimQvfr,      // Sim-QVFR is in the process
    Stopped,      // the mod's diagnostics stopped after a fault
    Starting,     // the session has no complete frame yet
    OtherThread,  // the game waits for, begins and ends its frames on different threads
    Failed,       // the runtime refused the inserted frames: off for the session
    Broken,       // the generated frames could not be drawn: off until the game restarts
    NoQuadViews,  // [quad] mode is not quad
    NoImage,      // no composed eyes: a menu, loading
    NoVectors,    // composed eyes without motion vectors: MSAA, no TAA
    FullRate,     // mode=auto: the game holds the refresh
};
struct Guards {
    bool wanted = false, vectorXr = false, simQvfr = false, stopped = false;
    bool started = false, sameThread = false, failed = false;
    bool warps = false;  // mode 2x or auto: the conditions below count
    bool broken = false, quadViews = true, image = true, vectors = true, fullRate = false;
};
Block Decide(const Guards& g);
const char* BlockText(Block b);  // for the log
const char* PlayerText(Block b);  // for the settings panel: why nothing is generated now, one sentence
Block Now();                      // what the last frame of the game was decided by

void SetApi(const Api& api);  // a new instance

// The game's xrWaitFrame, with the slot between filled first. `insertedTime`: the display time of the inserted frame, 0
// without one.
XrResult Wait(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state, XrTime& insertedTime);
void Began(XrSession session, XrResult result, double heldMs);  // after the game's xrBeginFrame, which took `heldMs`
// After the game's xrEndFrame: `submitted` as the runtime got it, `shouldRender` of the frame's xrWaitFrame.
void Ended(XrSession session, const XrFrameEndInfo* submitted, XrResult result, bool shouldRender);
void SessionEnding(XrSession session);  // before xrEndSession: no wait of the layer's stays in the runtime
void SessionGone();                     // before the session, its spaces and the overlay's swapchain go
void SwapchainCreated(XrSwapchain chain, const XrSwapchainCreateInfo& info);
void SwapchainGone(XrSwapchain chain);
void SpaceGone(XrSpace space);

// Frames the headset gets for one frame of the game: 2 with frame generation on, else 1.
int FramesPerGameFrame();
// Frames the runtime took since the start: the game's and the inserted ones.
void Totals(uint64_t& real, uint64_t& inserted);
// The motion vectors are needed now (framegen_source.h asks at every frame's start).
bool WantsInputs();
// Render thread, every frame: what the layer cannot see itself. A mode that cannot work here is logged once, with the
// reason. `poseFrozen`: the benchmark's fixed head pose, which the submitted poses do not show.
void OnFrame(bool openXrPath, bool layerLoaded, bool poseFrozen);
void NoteGpuMs(double ms);  // the GPU time of one frame of the game, as it is measured

}  // namespace qvfr::framegen
