// Frame generation inputs: each view's motion vectors, depth and jitter, once per frame, in the units a frame generator
// reads (the fields of SqvfrFramegenView in Sim-QVFR's mod SDK, which a mod can copy one by one).
//
// The host (framegen_source.h in the proxy) hands over the engine's own textures of a view; a compute pass makes this
// module's copies of them, since the engine shares its textures between the views and they change size with upscaling.
// Only D3D11 and the standard library here: no OpenVR, OpenXR, hooks, settings or composition.
//
// Nothing is made or kept while nobody asks (Request). All functions run on the render thread.
#pragma once

#include <d3d11.h>

#include <cstdint>
#include <string>

namespace qvfr::fginputs {

constexpr int kViews = 4;  // 0 outer L, 1 outer R, 2 focus L, 3 focus R

// One view's inputs. The textures are this module's, on the game's device, and valid until the view's next pass.
struct View {
    // Two-channel float: x right, y down, in the view's render pixels, from the pixel to its place in the frame before.
    ID3D11ShaderResourceView* motion = nullptr;
    // R32_FLOAT: depthTerms[0] + depthTerms[1] / distance, the distance in metres along the view's forward axis. It is
    // 1 at depthTerms[1] metres and falls towards 0 with the distance.
    ID3D11ShaderResourceView* depth = nullptr;
    uint32_t width = 0, height = 0;          // the textures
    uint32_t viewWidth = 0, viewHeight = 0;  // the view's render (the unit of the vectors)
    double depthTerms[2] = {};
    // 1: made for the last submitted frame, and the vectors span exactly the frame before it.
    int32_t fresh = 0;
    // 0: the vectors hold everything that moved the pixel, the head's own motion and, in a focus view, the move of its
    // window too: a still point's vector ends where the last frame's window showed it.
    int32_t headRemoved = 0;
    // How far the view's image is moved by the jitter, in the textures' texels (x right, y down): a point that projects
    // to p is found at p + jitter in the depth and in the vectors. The vectors themselves have no jitter in them.
    float jitter[2] = {};
    // Not made by this module.
    ID3D11ShaderResourceView* reactive = nullptr;
    ID3D11ShaderResourceView* glassOpaque = nullptr;
    ID3D11ShaderResourceView* glassComposed = nullptr;
};

// The engine's textures of a view at its TAA resolve.
struct Source {
    ID3D11Texture2D* motion = nullptr;  // R16G16 float or typeless: uv now - uv before, y down
    ID3D11Texture2D* depth = nullptr;   // R32 float or typeless: the distance along the view's forward axis / farM
    uint32_t motionSlice = 0, depthSlice = 0;
    uint32_t width = 0, height = 0;  // the view's render, from the textures' top left corner
    float jitter[2] = {};            // as View::jitter
    float nearM = 0.015f;            // depthTerms[1]
    // Metres at a depth of 1 in the engine's texture: in the second float of a 16-byte constant buffer, or farM without
    // one. The game's far plane changes with its camera, and only the GPU has this frame's.
    ID3D11Buffer* farBuffer = nullptr;
    float farM = 0;
};

using LogFn = void (*)(const char* line);
void SetLog(LogFn fn);

// Who needs the inputs, one bit each. The last one that goes releases everything.
enum User : uint32_t { kDebugSetting = 1, kGenerator = 2, kTest = 4 };
void Request(User who, bool on);
bool Wanted();

// Frame order: BeginFrame, Make for each view that renders, EndFrame when the frame goes to the compositor.
void BeginFrame();
// The compute pass; leaves the pipeline as it was. False: not made (the reason is logged once).
bool Make(ID3D11DeviceContext* c, int view, const Source& s);
// `cut`: the camera jumped in this frame (another camera, a teleport), so no view's vectors are of use.
void EndFrame(bool cut);

// The view's inputs for the last submitted frame (EndFrame); ask before the view's next pass. False: never made.
// Check `fresh` before any use.
bool Get(int view, View& out);

struct Stats {
    uint64_t frames = 0;             // EndFrame calls
    uint64_t made[kViews] = {};      // compute passes
    uint64_t fresh[kViews] = {};     // frames in which the view was fresh
    uint64_t missing[kViews] = {};   // not made in the frame
    uint64_t gap[kViews] = {};       // made, but not in the frame before
    uint64_t cut[kViews] = {};       // made, but the camera jumped
    uint64_t failed = 0;             // Make calls that failed
    uint64_t bytes = 0;              // this module's textures now
};
Stats GetStats();
void Release();  // device change, shutdown

}  // namespace qvfr::fginputs
