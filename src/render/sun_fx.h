// Screen-space sun effects of the focus views taken from outer (docs/ams2-renderer.md, "Godraye i flara słońca").
//
// The game draws crepuscular rays (CGodRayScreenEffect, "rendertoscreen" pass) and lens flares (CSunLensFlare sprites)
// additively into the view's HDR target, with sizes and positions in screen units of the view. A focus view (a zoomed
// part of outer) then gets rays and flares that do not match outer, and the focus window shows as a box. Instead:
// - outer L and outer R: each draw of these effects runs a second time into this module's accumulation texture of the
//   eye (same blend, no depth: the game draws them with depth off), so the texture holds what the effects added;
// - focus L and focus R: the game's draws of these effects are skipped, and one full-screen pass adds the eye's
//   accumulation into the focus HDR target, read at the same direction (the focus window's part of outer UV).
// The pass runs at the first effect draw of the focus group (the HDR target is bound) or, when the focus group draws
// none of them, at the first draw of the pass that follows the effects in outer (learned per frame; it must read the
// HDR target, e.g. the MSAA resolve).
// The screen dirt (a layer of the windscreen pass) is lit by the sun: its pixel shader reads the view's sun mask
// (godRayMaskMap_tex) at the pixel's screen position. The mask's glow has a radius in screen units, too small in a focus
// view, so the dirt fades there with the distance from the sun. A focus view's own draw of it gets the focus window's
// part of outer's mask instead. Not when MVR filled the focus view's mask from outer's already
// (mvrpass::SunMasksFromOuter).
// The effect shaders are recognised by the DXBC checksum of the bytecode the game creates them from (hooks on the
// device's CreatePixelShader and the context's PSSetShader, Draw and DrawIndexed, installed through a temporary WARP
// device at VR_Init). Unknown checksums (another game build): nothing changes.
#pragma once

#include <d3d11.h>

#include <cstdint>
#include <string>

namespace qvfr::sunfx {

// VR_Init in quad mode, once per process: the D3D11 hooks. Guards itself; false: the module stays off.
bool Install();
// Render thread, every frame start: `ctx` = the game's immediate context (null before the first Submit), `enabled` =
// setting and hotkey. Drops this module's D3D11 objects when the device changes.
void OnFrameStart(ID3D11DeviceContext* ctx, bool enabled);
// Eye groups (render thread): group 0 outer L, 1 outer R, 2 focus L, 3 focus R. A focus group gives the window it
// renders as a part of outer's UV (origin and size; the whole view = 0, 0, 1, 1).
void BeginGroup(int group, float originX, float originY, float scaleX, float scaleY);
void EndGroup();
// From quad's OMSetRenderTargets detour, after the real call: the bound render target 0 (only compared).
void OnSetTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv);

// DLAA (dlaa.h) in quad mode: one hook per D3D11 function, so DLAA's check of each DrawIndexed runs from this module's
// hook, before anything else. replace(c, count) true = DLSS replaced the draw (not forwarded); inside() true = a draw
// of DLSS itself (forwarded untouched). False: this module's draw hooks are not in place.
using DrawReplaceFn = bool (*)(ID3D11DeviceContext* c, UINT count);
using InsideFn = bool (*)();
bool SetDrawReplace(DrawReplaceFn replace, InsideFn inside);
// Sees every Draw and DrawIndexed DLSS did not replace, before it runs (framegen_source.h); null: no calls.
using DrawWatchFn = void (*)(ID3D11DeviceContext* c, UINT count);
void SetDrawWatch(DrawWatchFn watch);

// MVR pixel shader patch (mvr_ps.h): one hook per D3D11 function, so the game's pixel shaders made through this module's
// CreatePixelShader hook go through create(..., original, caller) instead of the original function (`caller`: the
// return address of the game's call). False: the hook is not in place.
using CreatePsFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*,
                                               ID3D11PixelShader**);
using CreatePsFilterFn = HRESULT (*)(ID3D11Device* dev, const void* code, SIZE_T len, ID3D11ClassLinkage* link,
                                     ID3D11PixelShader** out, CreatePsFn original, uintptr_t caller);
bool SetCreatePsFilter(CreatePsFilterFn create);

// O1 step 3 (MVR draws): the pixel shader bound on `c` without PSGetShader when this module's PSSetShader hook saw the
// immediate context's latest set since the latest NewPsEpoch (else read back once and kept for the epoch). Not
// referenced: valid while bound. Render thread. MVR starts an epoch at each pass's begin: a state change the hook does
// not see (DLSS's SwapDeviceContextState back) never runs inside a pass.
void NewPsEpoch();
ID3D11PixelShader* CurrentPs(ID3D11DeviceContext* c);
uint64_t PsReads();  // CurrentPs calls that read the shader back, so far

// The context's Draw and DrawIndexed below every detour (the context's own before the hooks are in).
void DrawRaw(ID3D11DeviceContext* c, UINT count, UINT start);
void DrawIndexedRaw(ID3D11DeviceContext* c, UINT count, UINT start, INT base);
// The four views (mvr_pass): PSSetShader below this module's hook, so CurrentPs stays the game's; how often the hook ran
// (the game's shader is bound again after each); whether CurrentPs comes from the hook on `c`.
void SetPsRaw(ID3D11DeviceContext* c, ID3D11PixelShader* ps);
uint32_t PsSets();
bool TracksPs(ID3D11DeviceContext* c);

std::string Describe();      // one part of the summary line
void LogStats(bool totals);  // a stats line, with the session totals at the end
void Shutdown();             // VR_Shutdown: D3D11 objects released (hooks stay)

// Bonnet reflection: the game's car paint pixel shaders map the reflected direction (in view space) onto
// CCaptureBonnetReflection's half-size image of the eye's scene (motionBlurMap_tex, scaled and clamped by
// bonnetReflectionAndClamp), drawn after each eye group's forward pass. A focus group's image is its own window, which
// moves with the gaze, so its car paint reflects the wrong part of the scene. With this on, the focus groups' car
// paint draws read the image outer of the same eye read in this frame (bound for the draw, the game's view back after
// it). The shaders are recognised by their reflection data at CreatePixelShader. Quad sets it every frame from
// [debug] bonnet_from_outer (live).
void SetBonnetFromOuter(bool on);
// With SetBonnetFromOuter on: every view's car paint reads the right eye's image. The shaders take the middle of the
// image for straight ahead, which it is not in the off-centre projections of VR, and each eye is off to its own side:
// the same spot of the paint then shows parts of the scene far apart in the two eyes (about 13 degrees with eye
// tangents of 1.38 outwards and 1.15 inwards). With one image the reflection lies in one place for both eyes. The
// right eye's image is the last one drawn in a frame, so outer L and outer R both read the one of the frame before.
// Only for eyes that look the same way (frame::EyesParallel): the direction is in the eye's own view space. Set every
// frame, live.
void SetBonnetOneImage(bool on);
// The four views (mvr_pass): outer L's car paint draws give every view its image. Outer R's image as its own car paint draws
// had it last (not referenced; null: not known, all views then read outer L's); one: the left eye's views read it too. False:
// the setting is off, each view reads the image of its own eye, which is not known here.
bool BonnetForViews(ID3D11ShaderResourceView*& right, bool& one);
// The effect of the pixel shader bound now that goes over the whole picture (rays, flare, screen dirt; else KindNone), and the
// eye group running now (-1: none).
enum Kind : int;
Kind ScreenEffect(int& group);
// Outer R's group ended without car paint draws of its own: its image is of this frame, as if they had read it.
void KeepBonnet();

// qvfr_proxy_smoke --sun-fx: hooks on the test device and pixel shaders registered as effect shaders.
enum Kind : int { KindNone = 0, KindRays = 1, KindFlare = 2, KindBonnet = 3, KindDirt = 4 };
bool TestInstall(ID3D11Device* dev, ID3D11DeviceContext* ctx);
void TestRegister(ID3D11PixelShader* ps, Kind kind);
struct TestState {
    unsigned long long replays = 0, skipped = 0, composites = 0, anchorComposites = 0, missed = 0, faults = 0;
    unsigned long long bonnetMade = 0, bonnetOuter = 0, bonnetFocus = 0, bonnetMissed = 0, bonnetLeft = 0;
    unsigned long long dirtCopies = 0, dirtFocus = 0, dirtMissed = 0;
};
TestState TestGet();

}  // namespace qvfr::sunfx
