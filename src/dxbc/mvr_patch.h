// Adds NVIDIA Multi-View Rendering position outputs to a compiled vertex shader (SM4/SM5 DXBC).
//
// The patched shader writes view 0 as before and, for each extra view n (1..3), an output
// NV_POSITION_VIEW_n_SEMANTIC = M_n * position, where M_n is a 4x4 matrix (4 rows) in a new constant buffer.
// Writes to the SV_Position register go to a new temp register; before every ret the shader copies that temp to the
// position output and writes the extra views. Create the result with NvAPI_D3D11_CreateVertexShaderEx and the
// NV_POSITION_SEMANTIC custom semantic named "NV_POSITION".
//
// With clip, the shader also gets per-view clip distances, so a view can be cut to a part of its render target slice
// (all slices share one size and one viewport): SV_ClipDistance0 = (1, 1, 1, 1) for view 0 and
// NV_CLIP_DISTANCE_0_VIEW_n_SEMANTIC = C_n * position for view n, where C_n holds 4 clip planes (4 rows; a point is kept
// where all four dot products are >= 0). Both are float4, as the driver requires (B5). Create the result with the
// NV_CLIP_DISTANCE_0_SEMANTIC custom semantic named "NV_CLIP_DISTANCE_0" in addition to NV_POSITION.
//
// With view0 (B20 K1), view 0 gets its own transform too, gated like the pixel shader patch: only while row K.x of
// the buffer holds kMvrVsMagic, SV_Position = M_0 * position and, with clip, SV_ClipDistance0 = C_0 * position.
// Otherwise (slot unbound outside the MVR pass, or a buffer of the game left there: 17 of the game's vertex shaders
// use slot 3) view 0 is written exactly as before.
//
// With api = Instanced the extra views need no NVIDIA card: every draw gets (1 + extraViews) times its instances, and the
// shader takes its view from SV_InstanceID (the instance modulo the number of views), so it runs once per view. Where the
// shader reads SV_InstanceID itself it gets the draw's own instance (the quotient). It writes
// that view's position to SV_Position and the view's slice and viewport to SV_RenderTargetArrayIndex and
// SV_ViewportArrayIndex. Each view has a viewport of its own (view n uses viewport n), so M_n maps to the whole clip space
// of view n and there are no clip distances and no transform of view 0 (clip and view0 must be off): clip distances
// from the vertex shader cost up to twice the GPU time of the geometry on AMD. The view number goes to the pixel shader
// as a plain output, kViewSemantic in register kViewReg; the pixel shader patch reads it with viewInput.
// All of it counts only while the key row holds kMvrVsMagic (ViewKeyRow): otherwise the shader is view 0 in slice 0, for
// draws with their own instance count. Set the key only for draws with the multiplied count, and bind input layouts whose
// per-instance step rates are multiplied too. Create the result with CreateVertexShader on a device with the D3D11.3
// option VPAndRTArrayIndexFromAnyShaderFeedingRasterizer.
//
// With eyes (Instanced with 3 extra views) one draw makes outer and focus of both eyes: view 1 is outer R, view 2 focus L,
// view 3 focus R (mvr_eyes.h). The right eye's constants are made in the shader, so view 1 has no matrix of its own and M_2
// and M_3 turn the clip space of outer into focus's, each for its eye. The place of M_1 holds EyeMatrices::clip; the
// other rows of the right eye follow the key row: EyeClipOffsetRow(), EyeViewRow() and EyeCameraRow().
//
// With eyes and pairs a draw has two instances, one per eye, and Multi-View Rendering makes focus of each: SV_Position is
// outer's of the instance's eye, NV_POSITION_VIEW_1 its focus in a corner of the slice with clip distances, as Nvapi with
// clip has it. SV_RenderTargetArrayIndex is the slice of outer (0, or the key row's of view 1); renderTargetIndexOffset adds
// focus's. The rows of the four instances stay where they are; PairRow(eye) follows them: M (4 rows) and C (4 rows) of the
// eye's focus. The pixel shader takes the view from the slice (MvrPsPatchOptions::pairs). Create the result as with Nvapi.
// With view0 too, outer lies in a corner of its slice as well: SV_Position = M_0 * position and SV_ClipDistance0 = C_0 *
// position with M_0 and C_0 at PairRow(2), the same for both eyes and without a gate.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "mvr_eyes.h"

namespace qvfr::dxbc {

enum class MvrApi { Nvapi, Instanced };

// The view number between the patched vertex and pixel shaders with MvrApi::Instanced (uint, 0 in view 0). The register
// is the last one of shader model 5, which the game's shaders do not use: both sides must have it in the same one.
constexpr uint32_t kViewReg = 31;
constexpr const char* kViewSemantic = "QVFR_VIEW";
// The register of SV_RenderTargetArrayIndex behind a vertex shader patched for MvrApi::Instanced.
constexpr uint32_t kSliceReg = kViewReg - 2;

struct MvrVsPatchOptions {
    MvrApi api = MvrApi::Nvapi;
    uint32_t cbSlot = 3;      // constant buffer slot for the matrices; must be unused by the shader
    uint32_t extraViews = 1;  // 1..3
    bool clip = false;        // add per-view clip distances
    bool view0 = false;       // view 0's gated transform M_0 (and C_0 with clip), see above
    bool eyes = false;        // Instanced: views 0..3 are outer L, outer R, focus L, focus R, see above
    bool pairs = false;       // with eyes: an instance per eye, focus by Multi-View Rendering, see above
    // Buffer layout: view n (1..3) has M_n at rows R*(n-1) .. R*(n-1)+3 and, with clip, C_n at the next 4 rows,
    // where R = RowsPerView(clip). With view0, view 0's rows follow at View0Row(): M_0 (4 rows), with clip C_0
    // (4 rows), then the key row K (K.x = kMvrVsMagic as uint bits turns them on). With Instanced: M_1..M_n (4 rows
    // each), then the key row (kMvrVsMagic, and as uint the slices of views 1, 2 and 3).
    static constexpr uint32_t RowsPerView(bool clip) { return clip ? 8 : 4; }
    static constexpr uint32_t View0Rows(bool clip) { return clip ? 9 : 5; }
    uint32_t View0Row() const { return RowsPerView(clip) * extraViews; }
    uint32_t View0KeyRow() const { return View0Row() + (clip ? 8 : 4); }
    constexpr uint32_t ViewKeyRow() const { return 4 * extraViews; }
    constexpr uint32_t EyeClipRow() const { return 0; }
    constexpr uint32_t EyeClipOffsetRow() const { return ViewKeyRow() + 1; }
    constexpr uint32_t EyeViewRow() const { return ViewKeyRow() + 2; }
    constexpr uint32_t EyeCameraRow() const { return ViewKeyRow() + 5; }
    constexpr uint32_t PairRow(uint32_t eye) const { return EyeCameraRow() + kEyeCameraRows + 8 * eye; }
    uint32_t Rows() const {
        return pairs ? PairRow(view0 ? 3 : 2)
               : eyes ? EyeCameraRow() + kEyeCameraRows
                    : View0Row() + (view0 ? View0Rows(clip) : api == MvrApi::Instanced ? 1 : 0);
    }
};

// The refusal reason (start of `err`) of a shader that declares the patch's constant buffer slot itself; the same text
// for the pixel shader patch.
constexpr const char* kSlotUsed = "constant buffer slot already used";

// Row K.x of the view 0 rows (as uint bits) that turns view 0's transform on, with Instanced the extra views ("QVFS").
constexpr uint32_t kMvrVsMagic = 0x53465651;

struct MvrVsPatchInfo {
    uint32_t positionReg = 0;
    uint32_t firstNewOutputReg = 0;  // first register this patch added
    uint32_t viewPositionReg = 0;    // NV_POSITION_VIEW_1 (views 2, 3 follow)
    uint32_t clipReg = 0;            // SV_ClipDistance0 of view 0 (with clip)
    uint32_t viewClipReg = 0;        // NV_CLIP_DISTANCE_0_VIEW_1 (with clip; views 2, 3 follow)
    uint32_t tempReg = 0;
    uint32_t scratchReg = 0;  // with view0: view 0's transform (this temp) and its gate (the next one, .x)
    uint32_t returns = 0;           // epilogues inserted
    uint32_t rewrittenOperands = 0;  // writes to the position register redirected to the temp
    uint32_t eyeConstants = 0;       // with eyes: constant registers that get the right eye's value
};

// The semantic name of view n's position output, as the HLSL MVR shaders declare it.
std::string MvrPositionSemantic(uint32_t view);
// The semantic name of view n's clip distance output (n >= 1).
std::string MvrClipSemantic(uint32_t view);

bool PatchVsForMvr(const void* code, size_t size, const MvrVsPatchOptions& opt, std::vector<uint8_t>& out,
                   MvrVsPatchInfo* info, std::string* err);

}  // namespace qvfr::dxbc
