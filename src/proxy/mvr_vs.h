// Vertex shaders of the game made ready to draw two views: with NVIDIA Multi-View Rendering where the graphics card has
// it, else by instancing.
//
// A hook on the device's CreateVertexShader patches every vertex shader the game creates (qvfr_dxbc PatchVsForMvr:
// one extra view with its position and clip distances, matrices in VS constant buffer slot 3; with [debug]
// mvr_vs_view0 also view 0's gated transform, B20 K1) and creates it through
// NvAPI_D3D11_CreateVertexShaderEx with the NV_POSITION and NV_CLIP_DISTANCE_0 semantics. Multi-View Rendering itself
// stays off, so the patched shaders draw view 0 only, as before (B1 case 0, B4 case 13). A refused patch or an NVAPI
// error gives the game the original shader and a log entry with the reason.
//
// A device for which NvAPI_D3D_QueryMultiViewSupport reports no Multi-View support (or any with [mvr] mode=instancing)
// gets the instanced patch (mvr_patch.h, MvrApi::Instanced) when its vertex shaders can write the array slice and the
// viewport: no NVAPI, view 1 is the second half of a doubled instance count (mvr_pass.h). Slot 3 then holds view 1's
// M_1 (rows 0..3) and the key row (row 4: the magic value and view 1's slice). Input layouts with per-instance data
// get a twin whose step rates are doubled.
//
// [debug] mvr_vs_patch=1 turns it on (default off; a change needs a game restart). The hook is installed at VR_Init in
// quad mode, through a temporary WARP device, like the sun effects module.
#pragma once

#include <d3d11.h>

#include <string>

namespace qvfr::mvrvs {

// Constant buffer slot of the view matrices (free in every scene VS of the capture, docs/mvr.md B2).
constexpr unsigned kCbSlot = 3;
// Rows of that buffer (mvr_patch.h): view 1's M_1 and clip planes (rows 0..7), then view 0's M_0, its clip planes C_0
// and the key row (rows 8..16, B20 K1; [debug] mvr_vs_view0; view 0 as before unless row 16.x = kMvrVsMagic). A buffer
// of this size suits shaders with or without view 0's rows.
constexpr unsigned kCbRows = 17;
constexpr unsigned kCbView0Row = 8;
constexpr unsigned kCbInstKeyRow = 4;  // Instanced: the key row

// VR_Init in quad mode with the setting on, once per process: NVAPI and the D3D11 hook. False: the module stays off.
bool Install();
// Render thread, every frame start: `ctx` = the game's immediate context (null before the first Submit). Checks once
// that the game's device calls the hooked CreateVertexShader.
void OnFrameStart(ID3D11DeviceContext* ctx);

// Any thread: how the device draws the second view (asked once per device, logged). None before Install and on a device
// without support for either way: its shaders stay as they are. Also used by mvr_ps and mvr_pass.
enum class Api { None, Nvapi, Instanced };
Api DeviceApi(ID3D11Device* dev);

// Instanced: the layout to bind for a draw with doubled instances in place of `il` (not referenced), null when `il` has
// no per-instance data or is null. Any thread.
ID3D11InputLayout* DoubledLayout(ID3D11InputLayout* il);

// Any thread: whether `vs` is a patched shader this module gave the game (false for null). `sum`: the DXBC checksum
// of the shader the game asked for (patched or not, "" when this module did not see it), 40 bytes.
bool IsPatched(ID3D11VertexShader* vs, char* sum = nullptr);
// O1: the same from the immediate context's thread only (its VSSetShader), without the lock on a hit.
bool IsPatchedRt(ID3D11VertexShader* vs);
// Any thread: `vs` is an original the patch refused because it declares kCbSlot itself; in an MVR pass it would read
// the pass's rows there instead of its own buffer. `sum` as in IsPatched (set only when true).
bool SlotClash(ID3D11VertexShader* vs, char* sum = nullptr);

std::string Describe();      // one part of the summary line
void LogStats(bool totals);  // a stats line when something changed, and at the end with the refusal reasons

// qvfr_proxy_smoke --mvr-vs: the hook on the test device (shaders from the test exe are patched too).
bool TestInstall(ID3D11Device* dev);
void TestSetEnabled(bool on);
struct TestState {
    unsigned long long made = 0, patched = 0, refused = 0, nvapiFailed = 0, skipped = 0, faults = 0, slotClash = 0;
    unsigned maxOutputReg = 0;
    unsigned layouts = 0;  // Instanced: input layouts with a twin
};
TestState TestGet();

}  // namespace qvfr::mvrvs
