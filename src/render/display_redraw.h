// The cockpit's displays (MFD, dash) drawn a second time for the focus views, or for both eyes without quad views, after which the displays pass of dlaa.cpp
// puts them over DLSS's result (shaders/dlaa.hlsl CSDisplays).
//
// The game draws a display as a mesh that reads a texture written at run time (RGBA8, one mip level). At the render size
// its thin strokes fall between the pixels and shimmer with the TAA jitter, and DLSS leaves trails of changing digits.
// Right before such a draw (sun_fx's DrawIndexed detour) the same draw goes out into targets of the module at DLSS's
// output size: the viewport scaled from the render size and moved against the jitter, the display's texture as a copy with
// all mip levels, its sampler without the mip bias. The draw keeps the game's shaders, constants and blend state; under a
// blended one lies what the scene's target held before it, enlarged. It writes the stencil of the module's depth target, which
// gives the coverage, and tests against the scene's depth, enlarged too: a display behind the cockpit (another car's) stays out.
// The stencil class 0x88 of the G-buffer then cuts the edge of what stands in front of the display to the pixel.
// In outer's MVR forward pass the focus view is view 1 (mvrpass::SecondViewNow), else the focus group's own draw is
// repeated. Without quad views each eye's scene ends with its own DLSS evaluation, so one set of targets serves both: what
// was drawn since the last evaluation is the eye's (Result takes it). The output size of each view comes from its latest
// DLSS evaluation (NoteOutput).
// The game's shaders of the track and the scenery read a buffer of the view's size (the ambient occlusion) in the same
// slot and format as a display's texture: such sizes are left out (IsViewTexture).
#pragma once

#include <d3d11.h>

namespace qvfr::displayredraw {

// Render thread, cheap: the module has not faulted.
bool Wanted();
// Before the game's DrawIndexed, everything of the draw bound. `draw(arg)` sends the draw out with the state bound then.
using DrawFn = void (*)(void* arg);
void OnDraw(ID3D11DeviceContext* c, DrawFn draw, void* arg);
// DLSS evaluates `view` (0 an eye without quad views, 1 outer L, 2 outer R, 3 focus L, 4 focus R): its render and output
// size.
void NoteOutput(int view, UINT iw, UINT ih, UINT w, UINT h);
// A texture of w x h belongs to one of the `n` view sizes: that size or 1/2, 1/4, 1/8 of it, or its shape in a size that
// is no power of two (a view at another render scale).
bool IsViewTexture(UINT w, UINT h, const UINT (*views)[2], int n);
// The colour and the coverage (.g of a uint2 view, not 0: covered) of the redrawn displays of `view` (0, 3 or 4), each a one-slice array view of w x h, once
// per evaluation. False: none were drawn. Not referenced, valid until the view's next draw.
bool Result(int view, UINT w, UINT h, ID3D11ShaderResourceView* srv[2]);
void OnFrameStart(bool dlss);  // DLSS or FSR runs; else the targets go
void LogStats();
void Shutdown();

// qvfr_proxy_smoke --mvr-forward: the context, eye group, frame number and projection offset in place of the game's
// (null context: off). group -1: without quad views.
void TestSetup(ID3D11DeviceContext* c, int group, unsigned long long frame, const float jitter[2]);
struct TestState {
    unsigned long long draws = 0, own = 0, skips = 0;
    bool dead = false;
};
TestState TestGet();

}  // namespace qvfr::displayredraw
