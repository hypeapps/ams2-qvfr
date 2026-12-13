// Frame generation 2x on the OpenXR path ([framegen] mode): the game at half the headset's refresh, the OpenXR layer
// (xr_layer.cpp) filling every other display slot. mode=repeat: pacing only, the inserted frame is the game's last one
// again (same images, poses and FOVs; the runtime reprojects it to the head). The state machine: framegen_pacer.h.
//
// No image is copied: xrEndFrame shows a swapchain's most recently released image, and the inserted frame goes out
// inside the game's next xrWaitFrame, before OpenComposite releases the next eye images (it copies the eyes in Submit).
// Only the layer structures are copied, since OpenComposite rewrites them for its next frame.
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
};
struct Guards {
    bool wanted = false, vectorXr = false, simQvfr = false, stopped = false;
    bool started = false, sameThread = false, failed = false;
};
Block Decide(const Guards& g);
const char* BlockText(Block b);  // for the log

void SetApi(const Api& api);  // a new instance

// The game's xrWaitFrame, with the slot between filled first. `insertedTime`: the display time of the inserted frame, 0
// without one.
XrResult Wait(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state, XrTime& insertedTime);
void Began(XrSession session, XrResult result);  // after the game's xrBeginFrame
// After the game's xrEndFrame: `submitted` as the runtime got it, `shouldRender` of the frame's xrWaitFrame.
void Ended(XrSession session, const XrFrameEndInfo* submitted, XrResult result, bool shouldRender);
void SessionEnding(XrSession session);  // before xrEndSession: no wait of the layer's stays in the runtime
void SessionGone();                     // before the session, its spaces and the overlay's swapchain go
void SwapchainGone(XrSwapchain chain);
void SpaceGone(XrSpace space);

// Frames the headset gets for one frame of the game: 2 with frame generation on, else 1.
int FramesPerGameFrame();
// Render thread, every frame: mode=repeat where the OpenXR layer does not run is logged once, with the reason.
void CheckPath(bool openXrPath, bool layerLoaded);

}  // namespace qvfr::framegen
