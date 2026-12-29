// Makes a compiled pixel shader (SM4/SM5 DXBC) draw an extra Multi-View Rendering view correctly (docs/mvr.md B9b).
//
// With MVR, every vertex shader output but the position reaches the pixel shader from view 0 (B1). The scene's
// forward shaders depend on the view in two ways (B2):
// - screen inputs: an input the shader divides by its own w (div r.xy, vN.xy, vN.w) is the screen UV times w of
//   view 0's position. The patch replaces each such input by a temp computed at the start:
//   v.xy = v.xy * S + v.w * O, where (S, O) is the identity in view 0 and row 0 of a new constant buffer otherwise;
//   Soft sprites (the game's light glows, smoke, sparks) get the screen UV divided in the vertex shader and only scale it:
//   mul r.xy, vN, screenSpaceDimensions.xy. The product becomes r.xy * S + O;
// - screen textures (by resource name, e.g. globalTexture0..4: G-buffer color, normals, linear depth, deferred
//   lights): in an extra view every instruction that reads one reads the extra view's texture in slot texBase + i
//   instead, and coordinates in UV (sample, gather, lod) are multiplied by row 1 first. Texel coordinates (ld) stay.
//   resinfo and sampleinfo keep the original texture.
// The view number comes from SV_RenderTargetArrayIndex (MVR sends each view to its render target array slice; the
// pixel shader can read it even though no vertex shader writes it, B1 cases 10 and 11), added as a new input. It counts
// only while row 2.x of the constant buffer holds kMvrPsMagic: the game draws some passes into array slices through
// geometry shaders that write SV_RenderTargetArrayIndex themselves (B9b in the game: 3 such shaders), and those must
// keep drawing as the original.
//
// View 0, and every slice without the magic value, computes exactly what the original shader computes: S = 1 and
// O = 0 are immediates (movc on the gated view number), and the extra view's textures are read only in the branch of
// a gated non-zero view. The new constant buffer and textures need not be bound unless MVR draws more than one view.
//
// Layout of the extra view (one view, slice 1 of a target of the outer size W x H, the focus image of size fw x fh in
// its top left corner, with its screen textures of the focus size):
//   row 0 = (S.x, S.y, O.x, O.y): with view 1's clip position x_1 = s.x * x_0 + o.x * w and y_1 = s.y * y_0 + o.y * w
//           and screen inputs u = 0.5 * ssd.x * (x + w), v = 0.5 * ssd.y * (w - y):
//           S = s, O.x = 0.5 * ssd.x * (1 + o.x - s.x), O.y = 0.5 * ssd.y * (1 - o.y - s.y);
//   row 1 = (W / fw, H / fh, 1, 1), so a UV of the corner of the outer-size slice addresses the focus-size texture;
//   row 2 = (kMvrPsMagic as uint bits, 0, 0, 0): the view number counts;
//   rows 3, 4 = the extra view's screen constants (B20 K4, MvrPsPatchOptions::screenConstants).
//
// With eyes the shader draws the four views of mvr_eyes.h (viewInput is required): view v (1..3) has its rows at 4 * v
// ((S, O), the UV scale, two screen constants) and its screen textures at texBase + (v - 1) * the number of screen textures.
// The key is in row 0, and the constants of the camera get the right eye's value in views 1 and 3 from row
// kMvrPsEyesCameraRow on.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "mvr_patch.h"

namespace qvfr::dxbc {

// A screen size constant of the shader: the components in `mask` (bit 0 = x) come from the extra view's row.
struct MvrScreenConstant {
    std::string name;
    uint32_t mask = 0xF;
};

struct MvrPsPatchOptions {
    uint32_t cbSlot = 3;    // constant buffer slot of the two rows; must be unused by the shader
    uint32_t texBase = 21;  // the extra view's screen texture i goes to slot texBase + i; must be unused
    std::vector<std::string> screenTextures = {"globalTexture0", "globalTexture1", "globalTexture2", "globalTexture3",
                                               "globalTexture4"};
    uint32_t unscaled = 0;  // bit i: screen texture i is not read at the screen's UV, its coordinates stay as they are
    uint32_t viewReg = 0;  // input register of SV_RenderTargetArrayIndex; 0 = the one after the last input
    // With vertex shaders patched for MvrApi::Instanced: the view number is their output kViewSemantic in kViewReg
    // (viewReg does not count) instead of SV_RenderTargetArrayIndex. Row 2.x turns it on as well.
    bool viewInput = false;
    bool eyes = false;  // four views, outer and focus of both eyes, see above
    // With eyes, behind vertex shaders patched with pairs: the view from SV_RenderTargetArrayIndex in kSliceReg, whose
    // slices 0..3 are outer L, focus L, outer R, focus R (viewInput off).
    bool pairs = false;
    // B20 K4: screen size constants (cbuffer variables by name from the reflection chunk, each a float4 at a register
    // start): in the extra view constant i comes from row 3 + i (the extra view's own screen size, so a clamp of a
    // texel to the size - 1 does not cut the focus image in the corner layout). viewportPixelDimensions is the size
    // twice: the shaders take texels from .zw and the pixel of a dither (sky dome, fading objects) from .xy.
    // screenSpaceDimensions.xy is the scale of the screen UV (1), not a size: it stays the shader's.
    std::vector<MvrScreenConstant> screenConstants = {{"viewportPixelDimensions", 0xF}, {"screenSpaceDimensions", 0xC}};
};

struct MvrPsPatchInfo {
    uint32_t screenInputs = 0;     // inputs transformed
    uint32_t screenInputMask = 0;  // bit per input register
    struct DividedInput {
        uint32_t reg, x, y;  // the input's components that hold the UV
    };
    std::vector<DividedInput> dividedInputs;  // the screen UVs divided in the vertex shader (each product got S and O)
    uint32_t textureMask = 0;      // bit i: screen texture i is read
    uint32_t wrapped = 0;          // instructions that read a screen texture (each got a branch for the extra view)
    uint32_t scaled = 0;           // of them with UV coordinates (scaled by row 1)
    uint32_t viewReg = 0;          // input register of SV_RenderTargetArrayIndex
    uint32_t firstTemp = 0;        // first temp register the patch added
    uint32_t temps = 0;            // temps the patch added
    // Per screen texture (option order): the shader's own texture register, kNoRegister when it reads none with a
    // branch. The extra view's copy then has to be bound at texBase + i.
    static constexpr uint32_t kNoRegister = 0xFFFFFFFFu;
    std::vector<uint32_t> textureRegs;
    uint32_t constantMask = 0;   // bit i: screen constant i is read (and replaced in the extra view)
    uint32_t constantReads = 0;  // operands that read one (rewritten)
    uint32_t eyeConstants = 0;   // with eyes: constant registers that get the right eye's value
    uint32_t constantsDynamic = 0;  // screen constants in a dynamically indexed constant buffer (left as they are)
};

enum class MvrPsPatchResult {
    Patched,    // `out` holds the patched shader
    NotNeeded,  // no screen input and no screen texture, with eyes also no constant of the eye or the screen: the original
                // shader is right for every view
    Refused,    // `err` says why
};

// The number of rows in the constant buffer, and the value of row 2.x (uint) that turns the view number on ("QVFR").
// Rows 3 and 4 (B20 K4): the extra view's screen constants (MvrPsPatchOptions::screenConstants).
constexpr uint32_t kMvrPsRows = 5;
constexpr uint32_t kMvrPsConstRow = 3;
constexpr uint32_t kMvrPsMagic = 0x52465651;
// The constant buffer with eyes.
constexpr uint32_t kMvrPsEyesKeyRow = 0;
constexpr uint32_t MvrPsEyesViewRow(uint32_t view) { return 4 * view; }
constexpr uint32_t kMvrPsEyesCameraRow = 4 * kEyeViews;
constexpr uint32_t kMvrPsEyesRows = kMvrPsEyesCameraRow + kEyeCameraRows;

// The refusal reason of a shader that declares one of the extra view's texture slots itself (kSlotUsed: the constant
// buffer slot).
constexpr const char* kTexSlotUsed = "texture slot for the extra view already used";

MvrPsPatchResult PatchPsForMvr(const void* code, size_t size, const MvrPsPatchOptions& opt, std::vector<uint8_t>& out,
                               MvrPsPatchInfo* info, std::string* err);

// A pixel shader of the module that reads the view number from SV_RenderTargetArrayIndex (a uint in a register of its own),
// made to read it from the vertex shader patched for MvrApi::Instanced: kViewSemantic in kViewReg.
bool ViewFromVertexShader(const void* code, size_t size, std::vector<uint8_t>& out, std::string* err);

// The size of a multisampled texture as the shader sees it (any shader model 4/5 pixel shader). In MVR's corner layout
// (outer smaller than the game's size) outer's multisampled targets are slice 0 of arrays of the game's size with
// outer's image in their top left corner, so a shader that turns a UV into texels by the texture's size (resinfo, the game's bloom
// and luminance passes) reads past outer's corner. The patch clamps each resinfo of a texture2dms(array) to a size
// from a new constant buffer:
//   row 0 = (width, height, kMsDimsMagic, 0) as uint: width and height count only while .z holds the magic value,
//   so the shader computes exactly what the original computes while the buffer is not bound (or holds other data).
// Width and height of the result are clamped (umin for the uint return type, min for float); depth and mip count
// stay. A resinfo with the rcpfloat return type, or into another register than a temp, stays as it is (counted).
constexpr uint32_t kMsDimsMagic = 0x534D5651;  // "QVMS"
struct MsDimsPatchInfo {
    uint32_t clamped = 0;  // resinfo instructions clamped
    uint32_t skipped = 0;  // resinfo of a multisampled texture left as it is
};
// Patched: `out` holds the shader with the clamps. NotNeeded: no resinfo of a multisampled texture. Refused: `err`.
MvrPsPatchResult PatchPsMsDims(const void* code, size_t size, uint32_t cbSlot, std::vector<uint8_t>& out,
                               MsDimsPatchInfo* info, std::string* err);

}  // namespace qvfr::dxbc
