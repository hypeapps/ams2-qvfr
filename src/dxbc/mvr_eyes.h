// The right eye in the left eye's pass: its constants inside the shader patches (MvrVsPatchOptions::eyes,
// MvrPsPatchOptions::eyes).
//
// One draw makes four views, and the game's constant buffers hold the left eye's values only. A patched shader reads the
// eye's constants through temps that its first instructions fill: in the left eye with the game's own values, in the
// right eye
// - the camera (view, viewI, projMatrix, viewProj, viewProjI, worldCameraPos of COMMON_BUFFER2) from kEyeCameraRows rows
//   of the patch's buffer;
// - the object matrices (worldViewProj, worldView of COMMON_BUFFER1) made from the left eye's with one matrix per frame.
// So every output that depends on the eye follows, not only the position, and a position made from the camera's matrices
// needs no other handling than one made from worldViewProj.
//
// The views, by number: 0 outer L, 1 outer R, 2 focus L, 3 focus R (bit 0: the eye, bit 1: focus). A draw with one
// instance is outer L alone, with two both outers.
//
// A shader that reads a constant of the eye the patches cannot make is refused, never drawn with the left eye's value.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "dxbc.h"

namespace qvfr::dxbc {

constexpr uint32_t kEyeViews = 4;
constexpr uint32_t EyeOfView(uint32_t view) { return view & 1; }
constexpr bool FocusView(uint32_t view) { return (view & 2) != 0; }

// The right eye's camera in a patch buffer, by row, as the fields are in COMMON_BUFFER2.
constexpr uint32_t kEyeView = 0, kEyeViewI = 4, kEyeProj = 8, kEyeViewProj = 12, kEyeViewProjI = 16, kEyeCameraPos = 20;
constexpr uint32_t kEyeCameraRows = 21;

// The right eye's object matrices from the left eye's. The matrices are row_major with row vectors, as the game's.
// A row r of worldViewProj: r_R.c = dot(r_L, clip[c]), and row 3 also + clipOffset. A row r of worldView:
// r_R.c = dot(r_L, view[c]) for c = x, y, z; w stays.
// The offset between the eyes has a term of its own because the object matrices are affine (w of a view space position is
// 1): getting that 1 back from clip space would divide by the near plane distance and lose precision.
struct EyeMatrices {
    float clip[4][4];
    float clipOffset[4];
    float view[3][4];
};
// view and proj: 16 floats each, as in COMMON_BUFFER2. False: the projections differ in depth, or are no perspective
// projections (the right eye cannot be made from the left eye's clip space).
bool MakeEyeMatrices(const float viewL[16], const float projL[16], const float viewR[16], const float projR[16],
                     EyeMatrices& out);

// Constants that depend on the eye or on the frame before and that the patches do not make: reading one refuses the shader.
extern const std::vector<std::string> kEyeRefusedConstants;
// Images of the eye's own passes that are not among the screen textures (the sun's mask, the scene drawn at a lower size):
// a pixel shader that reads one is refused.
extern const std::vector<std::string> kEyeRefusedTextures;

// The constants of the eye one shader reads; used by both patches.
class EyeConstants {
public:
    struct Options {
        uint32_t cbSlot = 3;     // the patch's constant buffer
        uint32_t cameraRow = 0;  // first of kEyeCameraRows rows
        bool object = false;     // the object matrices: EyeMatrices in the next rows
        uint32_t clipRow = 0, clipOffsetRow = 0, viewRow = 0;
    };
    // Finds them in the program (tokens from `firstInstr` on). False: refused, `err` says why.
    bool Scan(std::vector<Chunk>& chunks, const std::vector<uint32_t>& program, size_t firstInstr, const Options& opt,
              std::string* err);
    uint32_t Count() const { return static_cast<uint32_t>(regs_.size()); }  // registers read, one temp for each
    uint32_t CameraRegs() const;
    // Appends the instructions that fill the temps firstTemp .. firstTemp + Count() - 1; r<eyeTemp>.x is not 0 in the right eye.
    void Prologue(uint32_t firstTemp, uint32_t eyeTemp, std::vector<uint32_t>& out);
    // Makes one instruction read the temps. False: `err`.
    bool Rewrite(std::vector<uint32_t>& ins, std::string* err) const;

private:
    enum class Kind { Camera, Clip, View };
    struct Reg {
        Kind kind;
        uint32_t slot, reg;  // in the game's buffer
        uint32_t row;        // Camera: of the patch's camera rows; Clip, View: of the matrix
        uint32_t mask;       // components of the field
    };
    int Find(uint32_t slot, uint32_t reg) const;

    Options opt_;
    std::vector<Reg> regs_;
    uint32_t firstTemp_ = 0;
};

}  // namespace qvfr::dxbc
