// Frame generation 2x ([framegen] mode): the game at half the headset's refresh, every other refresh a frame of ours. This
// is the OpenXR path; the OpenVR one (framegen_vr.h) shares the modes, the conditions and the functions at the end.
//   2x      the generated frame is the game's last one moved on along its motion vectors (framegen_warp.h) to the moment
//           it is shown, and drawn from where the eyes are then, so the near things (the cockpit) move with the head in
//           every refresh. It keeps that frame's orientation: the runtime turns it with the head. The layers of other
//           kinds (the game's HUD) are shown again as they are.
//   auto    2x only while the game cannot hold the full refresh (framegen_auto.h), else nothing is generated.
//   repeat  developers: pacing only, the generated frame is the last one again.
//
// The session runs on a D3D11 device and a thread of ours. SteamVR holds the GPU work of a session's device until the last
// frame sent is about to be shown, so with the game's own device the runtime had room for about one refresh of GPU work
// between two frames: a game that needs more was never shown, only the frames generated from it. The layer therefore
// gives the runtime our device (xrCreateSession), OpenComposite textures of the game's device in place of the swapchains'
// images (framegen_share.h), and answers the game's frame calls itself: xrWaitFrame holds the game to its pace
// (framegen_pace.h), xrEndFrame hands the frame over. The presenter sends the runtime a frame in every refresh. From then
// on it also makes the runtime's swapchains: some runtimes cannot make one at any moment of their frame loop.
//
// This is settled when a session starts, with frame generation on: one that is off then never sees any of it, and every
// call goes to the runtime unchanged. Turned off later, the presenter shows the game's frames as they are.
//
// 2x starts once the vectors arrive and stops when they stay away (a menu, loading, MSAA), so the game then runs at its
// own rate. A single frame without them (a camera jump) is shown again.
#pragma once

#include <openxr/openxr.h>

#include <cstdint>
#include <filesystem>
#include <functional>

struct ID3D11Device;

namespace qvfr::framegen {

struct Api {
    PFN_xrWaitFrame wait = nullptr;
    PFN_xrBeginFrame begin = nullptr;
    PFN_xrEndFrame end = nullptr;
    PFN_xrEnumerateSwapchainImages images = nullptr;
    PFN_xrAcquireSwapchainImage acquire = nullptr;
    PFN_xrWaitSwapchainImage waitImage = nullptr;
    PFN_xrReleaseSwapchainImage release = nullptr;
    PFN_xrCreateSession createSession = nullptr;
    PFN_xrCreateSwapchain createSwapchain = nullptr;
    PFN_xrDestroySwapchain destroySwapchain = nullptr;
    PFN_xrDestroySpace destroySpace = nullptr;
    PFN_xrLocateViews locateViews = nullptr;  // without it a generated frame keeps the eye's place of the game's
};
// What the layer adds to the presenter's frames, on its thread.
struct Presenting {
    // Before the runtime's xrEndFrame: the frame to send in its place (the performance overlay added), or the same.
    std::function<const XrFrameEndInfo*(const XrFrameEndInfo*, bool shouldRender)> prepare;
    std::function<void(XrResult)> ended;
    // A frame sent: its display time, the refresh, whether it shows something new.
    std::function<void(XrTime time, int64_t period, bool fresh)> shown;
};

// Why the game runs at its own rate (None: 2x is on).
enum class Block {
    None,
    Off,          // [framegen] mode=off
    VectorXr,     // VectorXR is on in this game (its own frame generation)
    SimQvfr,      // Sim-QVFR runs in this game (its own frame generation)
    Stopped,      // the mod's diagnostics stopped after a fault
    Restart,      // the session started without it
    NoSharing,    // the graphics driver cannot give the session a device of its own
    Starting,     // the session has no complete frame yet
    Failed,       // the runtime did not give a frame call back: off until the game restarts
    Broken,       // the generated frames could not be drawn: off until the game restarts
    NoQuadViews,  // [quad] mode is not quad
    NoImage,      // no composed eyes: a menu, loading
    NoVectors,    // composed eyes without motion vectors: MSAA, no TAA
    FullRate,     // mode=auto: the game holds the refresh
};
struct Guards {
    bool wanted = false, vectorXr = false, simQvfr = false, stopped = false;
    bool own = true, sharing = true;  // the session runs on our device; it could
    bool started = false, failed = false;
    bool warps = false;  // mode 2x or auto: the conditions below count
    bool broken = false, quadViews = true, image = true, vectors = true, fullRate = false;
};
Block Decide(const Guards& g);
// Whether Sim-QVFR was started for this process. Registered as an implicit layer its DLL is in every OpenXR game, and
// passes every call through unless its launcher, or the layer itself in a game it knows, has set SIM_QVFR_INI.
bool SimQvfrStarted();
const char* BlockText(Block b);  // for the log
const char* PlayerText(Block b);  // for the settings panel: why nothing is generated now, one sentence
Block Now();                      // what the last frame of the game was decided by

void SetApi(const Api& api);  // a new instance
void SetPresenting(const Presenting& p);

// The game's calls, from the layer's hooks. The ones below that return false go to the runtime as they are.
//
// With frame generation on the runtime gets our device. `device`: the one the session runs on (the game's, or ours).
XrResult CreateSession(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session, ID3D11Device** device);
bool Owns(XrSession session);              // the session runs on our device
void SessionBegun(XrSession session);      // after xrBeginSession: the presenter starts with the game's first Wait
void SessionEnding(XrSession session);     // before xrEndSession: no call of the presenter's stays in the runtime
void SessionGone();                        // before the session, its spaces and the overlay's swapchain go
void SessionReleased();                    // after the runtime's session went: our device too
XrResult Wait(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state);
XrResult End(XrSession session, const XrFrameEndInfo* info, bool shouldRender);  // only with Owns
// On the presenter's thread (Presenting::prepare), before a swapchain of the layer's own: waits two refreshes, until the
// runtime is done beginning the frame. Elsewhere it returns at once.
void Quiet(XrSession session);
// The game may wait about four refreshes for it.
bool CreateSwapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* chain, XrResult& result);
bool DestroySwapchain(XrSwapchain chain, XrResult& result);
bool EnumerateImages(XrSwapchain chain, uint32_t capacity, uint32_t* count, XrSwapchainImageBaseHeader* images,
                     XrResult& result);
bool Acquire(XrSwapchain chain, uint32_t* index, XrResult& result);
bool WaitImage(XrSwapchain chain, XrResult& result);
bool Release(XrSwapchain chain, XrResult& result);
bool DestroySpace(XrSpace space);  // true: it goes once no frame uses it

// Both paths. Frames the headset gets for one frame of the game: 2 with frame generation on, else 1.
int FramesPerGameFrame();
// Since the start, of sessions on our device: the game's frames, and the refreshes that showed something new.
void Totals(uint64_t& game, uint64_t& shown);
// The motion vectors are needed now (framegen_source.h asks at every frame's start).
bool WantsInputs();
// Render thread, every frame: what the layer cannot see itself. A mode that cannot work here is logged once, with the
// reason. `poseFrozen`: the benchmark's fixed head pose, which the submitted poses do not show.
void OnFrame(bool openXrPath, bool layerLoaded, bool poseFrozen);
void NoteGpuMs(double ms);  // the GPU time of one frame of the game, as it is measured
double GameGpuMs();
bool PoseFrozen();  // the benchmark's fixed head pose, which the submitted poses do not show
std::filesystem::path TakeCapture();  // asked for with the key; empty when not
void CaptureTo(const std::filesystem::path& file);  // the next generated frames, for --framegen-replay

}  // namespace qvfr::framegen
