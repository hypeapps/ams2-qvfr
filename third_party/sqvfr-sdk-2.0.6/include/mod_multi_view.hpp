// SPDX-License-Identifier: MIT. Part of the Sim-QVFR mod SDK (its LICENSE); the rest of Sim-QVFR is PolyForm
// Noncommercial 1.0.0. Copyright (c) 2026 Williem3.
// Multi-view on D3D11 for a mod (AGENTS.md section 2, "Multi-view from the SDK"): what the core's multi-view shader
// service (SqvfrHost::multi_view_shaders_*) leaves on the game's own D3D11 objects, and the one constant buffer its
// twins read. Header-only and outside the ABI's tables: these are D3D11 private-data names and a constant buffer
// layout, the same in every Sim-QVFR that has the service. Nothing here is any game's.
//
// With the service installed (multi_view_shaders_install with attachTwins 1, before the game makes its device), every
// vertex shader the game creates carries its twins as private data, and every input layout its kind:
//
//   ID3D11VertexShader* twin = nullptr; UINT size = sizeof(twin);
//   if (SUCCEEDED(gameShader->GetPrivateData(sqvfr::kMultiViewTwin, &size, &twin)) && twin) { ...; twin->Release(); }
//
// (GetPrivateData of an interface hands it over with a reference: Release it, or keep it in a ComPtr.) A twin draws the
// game's view as view 0, unchanged, and a second view whose clip position is the game's remapped in x and y:
//
//   second = (a * x + b * w, c * y + d * w, z, w)
//
// with (a, b, c, d) the first vector of the vertex stage's constant buffer in slot kMultiViewRemapSlot, which the mod
// binds (multi_view_remap below makes it from the eye's and the focus view's edges). So the second view shares its
// eye's camera and differs only in the projection's scale and offset: the focus view. View 0 goes to viewport 0 and
// view 1 to viewport 1 of the bound target: set two viewports (the eye's outer view, its focus view: host->view_rect).
#pragma once

#include <guiddef.h>

#include <cstdint>

namespace sqvfr {

// On a game ID3D11VertexShader or ID3D11PixelShader, with the service installed with nameShaders 1: its DXBC checksum,
// 16 bytes (four little-endian words from offset 4 of its bytecode: what RenderDoc shows as the shader hash). The core
// names the shaders; which one is which is the mod's own list (bindings first, checksums as the fast path; the LMU mod's
// games/lmu/yebis_shaders.h is the worked example). Since 2.0.2; an older core names them only for its own LMU mod.
//
//   uint32_t c[4]; UINT size = sizeof(c);
//   if (SUCCEEDED(gameShader->GetPrivateData(sqvfr::kShaderChecksum, &size, c)) && size == sizeof(c)) { ... }
inline constexpr GUID kShaderChecksum = {0x7a2e9c43, 0x51d0, 0x4b8f, {0xa6, 0x3c, 0x0e, 0x94, 0x2b, 0x7f, 0x18, 0xc5}};
// On a game ID3D11VertexShader: its twin for NVIDIA's multi-view (an ID3D11VertexShader; draw with it between
// host->nvapi_set_two_views(context, 1, 1, 0) and (context, 0, 1, 0)). None: the shader couldn't be converted (the
// log's "no ... twin" line says why), and its draws show in the eye alone.
inline constexpr GUID kMultiViewTwin = {0x6d1c4a52, 0x3b8e, 0x4f61, {0x9a, 0x27, 0x5e, 0x10, 0xc3, 0x7b, 0x44, 0xd9}};
// On a game ID3D11VertexShader: its twin for instancing, any D3D11.3 GPU (an ID3D11VertexShader). Draw every draw with
// twice its instances (a draw without instances as an instanced one with 2): the twin takes the view from
// SV_InstanceID & 1 and gives the game's own code SV_InstanceID >> 1.
inline constexpr GUID kMultiViewInstancedTwin = {0x2f7c9e14, 0x58a1, 0x4b3d, {0x8e, 0x06, 0xc1, 0x9d, 0x4a, 0x72, 0x35, 0xb0}};
// On a game ID3D11InputLayout with per-instance data: its twin with every per-instance step rate doubled (an
// ID3D11InputLayout), to bind with the instanced twin so each pair of instances reads one instance's data.
inline constexpr GUID kMultiViewInstancedLayout = {0x91e3b6d0, 0x7c42, 0x4e85, {0xa3, 0x5f, 0x0d, 0x28, 0xe6, 0x19, 0xbc, 0x47}};
// On every game ID3D11InputLayout the service saw made: its kind (a UINT, below). Not there: the layout was made before
// the service hooked the device, and its kind isn't known (draw that draw for the eye alone).
inline constexpr GUID kMultiViewLayoutKind = {0x4c27a9e1, 0xd36b, 0x4f05, {0x8a, 0x71, 0x2e, 0xb4, 0x90, 0x5d, 0x13, 0xc8}};
inline constexpr std::uint32_t kMultiViewLayoutPerVertex = 1;    // no per-instance data: the layout as it is
inline constexpr std::uint32_t kMultiViewLayoutPerInstance = 2;  // per-instance data: bind kMultiViewInstancedLayout's twin

// The vertex stage's constant buffer slot the twins read the remap from. A game that binds its own buffer there in an
// eye pass: keep what it bound (VSGetConstantBuffers) and put it back after each of your draws.
inline constexpr std::uint32_t kMultiViewRemapSlot = 13;

// That buffer's contents (16 bytes; make the buffer 16 bytes, D3D11_BIND_CONSTANT_BUFFER).
struct MultiViewRemap {
    float a = 1, b = 0, c = 1, d = 0;
};

// The remap that takes an eye's clip position to its focus view's, from their edges as tangents in the order left,
// right, up, down (SqvfrViews4Frame's outerTan and focusTan: record the same edges you draw with).
inline MultiViewRemap multi_view_remap(const float (&eye)[4], const float (&focus)[4]) {
    MultiViewRemap r;
    const float w = focus[1] - focus[0], h = focus[2] - focus[3];
    if (!(w > 0) || !(h > 0))
        return r;
    r.a = (eye[1] - eye[0]) / w;
    r.b = ((eye[0] + eye[1]) - (focus[0] + focus[1])) / w;
    r.c = (eye[2] - eye[3]) / h;
    r.d = ((eye[3] + eye[2]) - (focus[3] + focus[2])) / h;
    return r;
}

// ---- Added 2026-12-06 (a core older than that has none of it: SqvfrHost::multi_view_shaders_slots says) ----

// The remap's slots, chosen (SqvfrHost::multi_view_shaders_slots; sqvfr::multi_view_shaders_slots in mod.hpp): a game
// that binds its own constant buffer at slot 13 in the passes you double can have the twins read theirs elsewhere, any
// D3D11 slot 0-13 its shaders don't declare (a shader that declares the slot gets no twin: the log's "the remap's
// constant buffer slot is in use"). Not called: kMultiViewRemapSlot for the vertex twins, as above, and
// kMultiViewPixelRemapSlot for the pixel-position twins below.
inline constexpr std::uint32_t kMultiViewPixelRemapSlot = 12;
inline constexpr std::uint32_t kMultiViewSlotCount = 14;  // the constant buffer slots a D3D11 shader can name: 0-13

// On a game ID3D11PixelShader that reads SV_Position (multi_view_shaders_option(SQVFR_MVS_PIXEL_POSITION_TWINS, 1)
// before the game makes its pixel shaders): its twin (an ID3D11PixelShader), which reads SV_Position.xy moved to where
// that pixel lies on the EYE's screen inside the focus view's rectangle, and as it was elsewhere. Bind it instead of the
// game's for the doubled draws whose shader works out a screen or world position from SV_Position with the eye's
// matrices (screen-space effects, deferred decals, soft particles): the focus view's pixels then compute as the eye's
// would at that point. It reads MultiViewPixelRemap from the pixel stage's constant buffer in the pixel slot
// (kMultiViewPixelRemapSlot unless chosen). A shader that doesn't read SV_Position gets none (it needs none).
inline constexpr GUID kMultiViewPixelPositionTwin = {0x5b0e7d39, 0xa2c4, 0x4f17, {0x86, 0x3d, 0x19, 0xe8, 0x72, 0x4a, 0xc5, 0x0b}};

// The pixel-position twin's constant buffer (64 bytes: make the buffer 64 bytes, D3D11_BIND_CONSTANT_BUFFER): two
// rectangles of the target, each with the map that takes a pixel inside it to the eye's screen. A pixel at p
// (SV_Position.xy, in target pixels) inside area k's rect (x0 <= p.x < x1, y0 <= p.y < y1) reads p * scale + offset;
// anywhere else p as it is. Two areas: both eyes' focus views in one target, or one eye's alone (the other left as
// default-constructed: no pixel is inside it).
struct MultiViewPixelRemap {
    struct Area {
        float rect[4] = {0, 0, 0, 0};         // x0, y0, x1, y1 in target pixels (the focus view's viewport)
        float scaleOffset[4] = {1, 1, 0, 0};  // scale x, y, then offset x, y
    } area[2];
};
static_assert(sizeof(MultiViewPixelRemap) == 64, "the twin reads four vectors");

// Area `k` (0 or 1) for a focus view drawn in `focusViewport` (x, y, width, height in target pixels) whose picture lies
// over `onEye` of the eye's screen (x, y, width, height in the pixels the eye view is drawn in).
inline void multi_view_pixel_remap(MultiViewPixelRemap& r, int k, const float (&focusViewport)[4], const float (&onEye)[4]) {
    if (k < 0 || k > 1 || !(focusViewport[2] > 0) || !(focusViewport[3] > 0))
        return;
    MultiViewPixelRemap::Area& a = r.area[k];
    a.rect[0] = focusViewport[0];
    a.rect[1] = focusViewport[1];
    a.rect[2] = focusViewport[0] + focusViewport[2];
    a.rect[3] = focusViewport[1] + focusViewport[3];
    a.scaleOffset[0] = onEye[2] / focusViewport[2];
    a.scaleOffset[1] = onEye[3] / focusViewport[3];
    a.scaleOffset[2] = onEye[0] - focusViewport[0] * a.scaleOffset[0];
    a.scaleOffset[3] = onEye[1] - focusViewport[1] * a.scaleOffset[1];
}

// The same from the views' edges: the eye drawn in `eyeViewport` over tangents `eye`, the focus view in `focusViewport`
// over tangents `focus` (left, right, up, down, as multi_view_remap takes them: the edges you draw with).
inline void multi_view_pixel_remap(MultiViewPixelRemap& r, int k, const float (&eyeViewport)[4], const float (&eye)[4],
                                   const float (&focusViewport)[4], const float (&focus)[4]) {
    const float w = eye[1] - eye[0], h = eye[2] - eye[3];
    if (!(w > 0) || !(h > 0))
        return;
    const float onEye[4] = {eyeViewport[0] + (focus[0] - eye[0]) / w * eyeViewport[2],
                            eyeViewport[1] + (eye[2] - focus[2]) / h * eyeViewport[3],
                            (focus[1] - focus[0]) / w * eyeViewport[2], (focus[2] - focus[3]) / h * eyeViewport[3]};
    multi_view_pixel_remap(r, k, focusViewport, onEye);
}

// ---- Added 2026-12-06: textures made wider than the game asks (SqvfrHost::texture_widen) ----

// On a game ID3D11PixelShader that asks a multisampled texture its size (resinfo on a Texture2DMS or Texture2DMSArray:
// HLSL's GetDimensions; multi_view_shaders_option(SQVFR_MVS_MS_DIMS_TWINS, 1) before the game makes its pixel shaders):
// its MS-dims twin (an ID3D11PixelShader), which answers those sizes from the pixel stage's constant buffer in the
// pixel slot (kMultiViewPixelRemapSlot unless chosen) instead of the texture's own: bind it instead of the game's for a
// draw whose multisampled texture was widened, with that texture's asked size in its row (MultiViewPixelConstants
// below), and the shader reads it as the game made it. A shader without the pattern gets none.
inline constexpr GUID kMultiViewMsDimsTwin = {0x83d2e1a7, 0x4f6b, 0x4c19, {0xb2, 0x5e, 0x7a, 0x01, 0x96, 0xd4, 0x3c, 0x6f}};
// On every game ID3D11PixelShader with that pattern (twinned or not: a twin refused, "the remap's constant buffer slot
// is in use"): the texture registers it asks, a 128-bit mask (four UINTs: bit t % 32 of word t / 32).
inline constexpr GUID kMultiViewMsDimsRegisters = {0x1e5a9c40, 0x67d3, 0x4a8e, {0x91, 0x2f, 0xc8, 0x53, 0x0b, 0x7e, 0xa4, 0x16}};

// One texture register's row: the size the twin answers (its uint and float forms; multi_view_ms_dims fills both).
struct MultiViewMsDims {
    std::uint32_t width = 0, height = 0;
    float rcpWidth = 0, rcpHeight = 0;
};
static_assert(sizeof(MultiViewMsDims) == 16, "one row");

// The pixel slot's whole constant buffer as the pixel twins read it: the pixel-position remap's four rows, then one row
// per texture register t0-t127 (row 4 + t). Both twins fit one buffer: a draw that needs either binds this. Make the
// buffer as large as the rows the twin reads (16 x (4 + the highest register asked + 1) bytes, or all of it: 2112).
inline constexpr std::uint32_t kMultiViewMsDimsFirstRow = 4;
struct MultiViewPixelConstants {
    MultiViewPixelRemap remap;
    MultiViewMsDims dims[128];
};
static_assert(sizeof(MultiViewPixelConstants) == 64 + 128 * 16, "four remap rows, then 128 texture rows");

// Texture register `t`'s asked size.
inline void multi_view_ms_dims(MultiViewPixelConstants& c, std::uint32_t t, std::uint32_t width, std::uint32_t height) {
    if (t >= 128 || !width || !height)
        return;
    c.dims[t] = {width, height, 1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height)};
}

// ---- Added 2026-12-07: shaders the service saw made (SQVFR_MVS_MARK_SEEN) ----

// On every game ID3D11VertexShader and ID3D11PixelShader whose creation the service examined
// (multi_view_shaders_option(SQVFR_MVS_MARK_SEEN, 1) before the game makes its shaders): a UINT 1. Not there: the shader
// was made before the service hooked or adopted its device (or the option was off), so it has none of the service's
// twins or marks, and its bytecode isn't known: a mod that must change how such a shader reads (a widened texture's
// size) changes what it reads instead (an asked-size copy). The service's own twins don't carry it.
inline constexpr GUID kMultiViewShaderSeen = {0x4a9d2e61, 0xc03b, 0x4f7a, {0x9e, 0x15, 0x63, 0xb8, 0x0d, 0x47, 0xe2, 0x9c}};

// ---- Added 2026-12-08: which shader a seen one is, and what its bytecode does (SQVFR_MVS_MARK_SEEN) ----

// On every shader carrying kMultiViewShaderSeen (the same option, the same shaders; a second GUID so kMultiViewShaderSeen
// stays the UINT older mods read): a MultiViewShaderIdentity, sized (read `size` bytes at most; a later core may append).
// `hash` is the shader's name in the service's log ("pixel shader bc9c3b0a75416989": multi_view_shader_name below) and
// in SQVFR_MVS_DUMP_SHADERS's file names: the DXBC container's checksum, its first 8 bytes. `facts` (kMultiViewFact*):
// what the service's walk of the bytecode found, cheaply (the instructions present, not where they lead).
inline constexpr GUID kMultiViewShaderIdentity = {0x9b1f4c72, 0x3e08, 0x4d61, {0xa7, 0x2c, 0x58, 0x0e, 0xd3, 0x91, 0x6b, 0x24}};
struct MultiViewShaderIdentity {
    std::uint32_t size = sizeof(MultiViewShaderIdentity);
    std::uint32_t facts = 0;
    std::uint64_t hash = 0;
};
static_assert(sizeof(MultiViewShaderIdentity) == 16, "size, facts, hash");
enum : std::uint32_t {
    kMultiViewFactExamined = 1u << 0,    // the bytecode was walked (the other bits mean something)
    kMultiViewFactVertex = 1u << 1,      // a vertex shader (else a pixel shader)
    kMultiViewFactResinfo = 1u << 2,     // resinfo (GetDimensions) on any texture
    kMultiViewFactResinfoMs = 1u << 3,   // resinfo on a Texture2DMS / Texture2DMSArray
    kMultiViewFactSampleInfo = 1u << 4,  // sampleinfo (GetDimensions' sample count, or GetRenderTargetSampleCount)
    kMultiViewFactSamplePos = 1u << 5,   // samplepos (GetSamplePosition)
    kMultiViewFactLoadMs = 1u << 6,      // ld2dms (Load of a multisampled texture)
    kMultiViewFactLoad = 1u << 7,        // ld (Load of a single-sampled texture or buffer)
    kMultiViewFactLoadOffset = 1u << 8,  // a ld / ld2dms with an immediate texel offset (a neighbour read: Load(p, s, o))
    kMultiViewFactSample = 1u << 9,      // sample / gather of any kind
    kMultiViewFactPosition = 1u << 10    // a pixel shader that reads SV_Position
};
// ---- Added 2026-12-08 (0.3.7's): a widened multisampled texture sampled through a Texture2D declaration ----

// On a game ID3D11PixelShader that samples a texture it declares as a plain Texture2D (sample / sample_l / sample_b /
// sample_c / gather4 ... by normalized coordinates; multi_view_shaders_option(SQVFR_MVS_SAMPLE_SCALE_TWINS, 1) before the
// game makes its pixel shaders): its sample-scale twin (an ID3D11PixelShader), which multiplies each such address by its
// register's row of the pixel slot's constant buffer (MultiViewPixelConstantsScaled below). A game that binds a widened
// multisampled texture's view where its shader declares a Texture2D reads it as a 2D texture of the REAL width (on
// NVIDIA and WARP alike): UV 0..1 then spans the room too. Bound instead of the game's with (asked / real width, asked /
// real height) in that register's row, the draw reads the eye's part with the asked texture's texel coordinates and
// filter weights. sample_d (explicit gradients) gets no twin.
inline constexpr GUID kMultiViewSampleScaleTwin = {0x861b8c6e, 0xe6dc, 0x4cc5, {0x97, 0x8a, 0xbb, 0x29, 0x77, 0x09, 0x0c, 0x80}};
// On every game ID3D11PixelShader that samples a Texture2D (twinned or not): those registers, a 128-bit mask (four
// UINTs: bit t % 32 of word t / 32).
inline constexpr GUID kMultiViewSampleScaleRegisters = {0xb13920b2, 0x288a, 0x46a5, {0x9a, 0x38, 0x7c, 0x0c, 0xb6, 0x97, 0x9f, 0x73}};

// One texture register's scale row (the twin reads x and y; z and w stay 1).
struct MultiViewSampleScale {
    float x = 1, y = 1, z = 1, w = 1;
};
static_assert(sizeof(MultiViewSampleScale) == 16, "one row");
// The scale rows follow the MS-dims rows: row 132 + t for texture register t.
inline constexpr std::uint32_t kMultiViewSampleScaleFirstRow = 132;
// The pixel slot's buffer when a draw binds the sample-scale twin: MultiViewPixelConstants as before, then 128 scale
// rows (4160 bytes; the twin declares 132 + its highest register + 1 rows: make the buffer this whole size).
struct MultiViewPixelConstantsScaled {
    MultiViewPixelConstants base;
    MultiViewSampleScale scale[128];
};
static_assert(sizeof(MultiViewPixelConstantsScaled) == sizeof(MultiViewPixelConstants) + 128 * 16, "then 128 scale rows");
// Texture register `t` read at (asked / real) of its real size: the scale (askedWidth / width, askedHeight / height).
inline void multi_view_sample_scale(MultiViewPixelConstantsScaled& c, std::uint32_t t, std::uint32_t askedWidth,
                                    std::uint32_t askedHeight, std::uint32_t width, std::uint32_t height) {
    if (t >= 128 || !askedWidth || !askedHeight || !width || !height)
        return;
    c.scale[t].x = static_cast<float>(askedWidth) / static_cast<float>(width);
    c.scale[t].y = static_cast<float>(askedHeight) / static_cast<float>(height);
}

// On every game ID3D11VertexShader and ID3D11PixelShader whose creation the service examined, with
// multi_view_shaders_option(SQVFR_MVS_SHADER_RESOURCES, 1) set before: the texture registers its bytecode declares
// (MultiViewShaderResources, sized: read `size` bytes at most). A register the shader doesn't declare is never read,
// whatever the game leaves bound there. Not there: not examined, or a bytecode whose declarations couldn't be walked.
inline constexpr GUID kMultiViewShaderResources = {0x2168a373, 0xbf7f, 0x4ded, {0xa4, 0xd4, 0x95, 0x42, 0xa7, 0x88, 0xca, 0x2d}};
struct MultiViewShaderResources {
    std::uint32_t size = sizeof(MultiViewShaderResources);
    std::uint32_t reserved = 0;
    std::uint32_t declared[4] = {};      // any kind (dcl_resource, raw, structured): bit t % 32 of word t / 32
    std::uint32_t multisampled[4] = {};  // of those, declared Texture2DMS / Texture2DMSArray
};
static_assert(sizeof(MultiViewShaderResources) == 40, "size, reserved, two masks");

// ---- Added 2026-12-08: an input layout made before the device was seen (SQVFR_MVS_INPUT_ECHO) ----

// On every game ID3D11VertexShader whose creation the service examined, with
// multi_view_shaders_option(SQVFR_MVS_INPUT_ECHO, 1) set before: what its input-echo probe needs. A layout made before
// the service hooked or adopted the device carries no kMultiViewLayoutKind, and D3D11 can't say what it holds; whether a
// doubled draw (twice its instances) reads per-instance data through it can be measured instead. kMultiViewInputEchoStride
// (a UINT): the bytes one vertex of the echo streams out; 0: the shader reads nothing from its layout (only system values,
// or no input), so any layout doubles as it is, no probe needed. With a stride: kMultiViewInputEcho (an
// ID3D11VertexShader whose input signature is the shader's and which writes every input it reads from its layout, bit for
// bit, to ECHO<k> in order) and kMultiViewInputEchoStreamOut (an ID3D11GeometryShader made from the echo with
// CreateGeometryShaderWithStreamOutput: ECHO<0..n-1>, their components in order, one buffer, that stride, no rasterized
// stream). Drawn with the game's layout, every vertex buffer slot reading a pattern, one point at StartInstanceLocation 0,
// 1 and 65537: the three streamed vertices differ exactly when an input the shader reads is per-instance data (step rate
// > 0) - under such a layout a doubled draw's second instance would read another instance's data. Not there: not
// examined, or no echo could be made (a shader the probe can't serve: keep drawing as for a layout of unknown kind).
inline constexpr GUID kMultiViewInputEcho = {0x6e2b91d4, 0x0f37, 0x4a6c, {0xb5, 0x18, 0x93, 0xd0, 0x4e, 0x7a, 0x21, 0xc6}};
inline constexpr GUID kMultiViewInputEchoStreamOut = {0x1d74c3a8, 0x9b25, 0x4e0f, {0x8c, 0x61, 0x2a, 0xf7, 0x05, 0xbe, 0x93, 0x4d}};
inline constexpr GUID kMultiViewInputEchoStride = {0xa38f0e61, 0x54d2, 0x4b97, {0x9e, 0x2c, 0x71, 0x0b, 0xd6, 0x48, 0xe5, 0x3a}};

// The hash as the service's log and file names write it: 16 hex digits (the checksum's first two words, in order).
inline void multi_view_shader_name(std::uint64_t hash, char (&out)[17]) {
    static const char digits[] = "0123456789abcdef";
    const std::uint32_t words[2] = {static_cast<std::uint32_t>(hash), static_cast<std::uint32_t>(hash >> 32)};
    for (int w = 0; w < 2; ++w)
        for (int i = 0; i < 8; ++i)
            out[w * 8 + i] = digits[(words[w] >> (28 - 4 * i)) & 0xf];
    out[16] = 0;
}

}  // namespace sqvfr
