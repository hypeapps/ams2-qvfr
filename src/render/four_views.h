// Outer and focus of both eyes in outer L's passes: the game's shaders patched for four views (mvr_eyes.h) and the
// constants they need. mvr_pass draws with them ([debug] mvr_four_views).
//
// Shaders: the hooks of mvr_vs and mvr_ps give this module the bytecode of every shader the game makes (kept once per
// checksum). The patched ones are made on a worker thread, ahead of their first use (MakeAhead); one a draw asks for goes
// first. A pass draws the old way until all of its shaders are ready, so nothing stalls a frame, but such a frame costs more.
//
// Constants: a compute shader makes the right eye's camera and object matrices from the left eye's window of VS and PS
// constant buffer 12 as the draw binds it, into the patch's two buffers. One pair per window, so a camera that changes
// inside a pass takes its own. Nothing is read back. The object matrices need no window (one matrix per frame).
//
// Camera check: now and then the right eye's window of a pass of its own is copied and compared, some frames later,
// with the one made from the left eye's. The passes with four views wait for the first good result, and a bad one stops them.
#pragma once

#include <d3d11_1.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace qvfr::fourviews {

constexpr unsigned kCameraSlot = 12;  // COMMON_BUFFER2
constexpr unsigned kViews = 4;        // 0 outer L, 1 outer R, 2 focus L, 3 focus R
constexpr unsigned kMaxWindows = 12;  // camera windows of a pass
// Screen textures of the pixel shader patch: as mvrps::kTextures, and the image the car paint's bonnet reflection reads
// (sun_fx.h), which is no image of the screen: read at the shader's own coordinates.
constexpr unsigned kTextures = 7;
constexpr unsigned kBonnet = 6;

// ---------------------------------------------------------------- shaders

// Any thread, from the creation hooks: `shader` is what the game got for this bytecode.
void NoteVs(ID3D11VertexShader* shader, const void* code, size_t len);
void NotePs(ID3D11PixelShader* shader, const void* code, size_t len);
// A shader these patches do not take. D3D11 may give it the address of a released one, whose bytecode must not stay under it.
void Forget(ID3D11DeviceChild* shader);
// A layout with per-instance data: draws with four views need its step rates times the number of views.
void NoteLayout(ID3D11InputLayout* il, const D3D11_INPUT_ELEMENT_DESC* e, UINT n, const void* code, size_t len);

enum class State {
    Missing,    // not seen by the hooks
    Pending,    // the worker makes it
    Ready,
    NotNeeded,  // pixel shaders: the game's own is right for every view
    Refused,    // `why`
};
struct Shader {
    State state = State::Missing;
    ID3D11DeviceChild* patched = nullptr;  // Ready; not referenced (kept until Release)
    bool camera = false;    // reads VS or PS constant buffer 12: the rows must be of the window it reads
    uint8_t slot[kTextures] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};  // the game's slots of the screen textures it reads
    uint8_t slotMask = 0;   // bit k set when slot[k] != 0xFF
    // A refused shader of the sun's masks: sunScreenPos is all it reads of the eye, at this float of this buffer.
    bool sun = false;
    uint8_t sunSlot = 0;
    uint16_t sunAt = 0;
    bool eyeFree = false;   // reads nothing of the eye in its constants
    const char* why = "";   // Refused, static or kept text
    const char* sum = "";   // the DXBC checksum
};
// Render thread. The first call for a shader queues it (Pending).
const Shader& Vs(ID3D11VertexShader* vs, ID3D11Device* dev);
const Shader& Ps(ID3D11PixelShader* ps, ID3D11Device* dev);
// The same for draws with an instance per eye whose focus NVIDIA Multi-View Rendering makes (MvrVsPatchOptions::pairs).
// corner: outer lies in a corner of its slice too (the corner layout of mvr_pass).
const Shader& PairVs(ID3D11VertexShader* vs, bool corner, ID3D11Device* dev);
const Shader& PairPs(ID3D11PixelShader* ps, ID3D11Device* dev);
// Both the four-instance and pair pixel shaders in one lookup.
void PsAndPair(ID3D11PixelShader* ps, ID3D11Device* dev, bool wantPair, const Shader*& outPs, const Shader*& outPair);
// Render thread: whether a shader asked for by Vs or Ps for the first time gets the one for an instance per eye in the same
// go, before its own is Ready; corner as for PairVs.
void MakePairsToo(bool on, bool corner);
// Render thread, once per frame with the four views on, after MakePairsToo: the shaders the game has made so far go to the
// worker, a part of them per call.
void MakeAhead(ID3D11DeviceContext* c);
// Render thread: the layout to bind for a draw with `views` times its instances; null: `il` needs none. `failed`: it needs
// one that could not be made.
bool HasLayouts();  // some layout has per-instance data (cheap)
uint32_t LayoutGen();  // bumped whenever a layout entry is added or replaced
ID3D11InputLayout* Layout(ID3D11InputLayout* il, unsigned views, ID3D11Device* dev, bool& failed);
// The shader reads VS constant buffer 12 (from the bytecode, without making anything).
bool ReadsCamera(ID3D11VertexShader* vs);
// This thread makes a shader or a layout of this module: the creation hooks leave it as it is.
bool Making();

// ---------------------------------------------------------------- the right eye's constants

// The engine's camera of both eyes in this frame (row vectors, z forward), the projections without the jitter.
struct Eyes {
    bool valid = false;
    const char* why = "no eyes yet";  // static text
    float view[2][16] = {}, proj[2][16] = {};
};
// Quad, at outer L's CBeginEye, every frame the four views are wanted.
void SetEyes(const Eyes& eyes);
const char* EyesWhy();  // null: this frame's eyes can be used

// The rows of the patch's buffers that do not depend on the camera: MvrVsPatchOptions with eyes, mvr_ps_patch.h with eyes.
constexpr unsigned kVsRows = 62, kPsRows = 37;
constexpr unsigned kVsPairRow = 38;  // PairRow: 8 rows per eye, then 8 of outer in the corner layout
struct StaticRows {
    float vs[kVsRows][4] = {}, ps[kPsRows][4] = {};
};
struct Rows {
    ID3D11Buffer *vs = nullptr, *ps = nullptr;  // not referenced
};
// The rows of the right eye's object matrices (EyeMatrices); jx, jy: the jitter in the game's projections (NDC). False:
// this frame's eyes give none.
bool ObjectRows(float jx, float jy, float vs[kVsRows][4]);
// Render thread. A new pass: the rows made before no longer count. `base`: buffers with `rows` alone, for shaders that do
// not read the camera. False: no D3D11 objects.
bool BeginRows(ID3D11DeviceContext1* c, const StaticRows& rows, Rows& base);
// The same for the pass's targets of another size (set 1; a further call replaces them). The rows depend on the size: the
// engine divides the jitter by it.
bool SecondRows(ID3D11DeviceContext1* c, const StaticRows& rows, Rows& base);
// The buffers for the left eye's window of constant buffer 12 (first and num in constants, num 0: the whole buffer), made at
// its first use in the pass, with the rows of `set` (0 or 1). False: not made (`why`).
bool RowsFor(ID3D11DeviceContext1* c, int set, ID3D11Buffer* window, UINT first, UINT num, Rows& out, const char** why);
// A copy of a constant buffer window with sunScreenPos at float `at` moved to the right eye (not referenced, valid until the
// next call for the same `stage` 0 or 1). Null: not made.
ID3D11Buffer* SunFor(ID3D11DeviceContext1* c, int stage, ID3D11Buffer* window, UINT first, UINT num, UINT at);

// The right eye's camera rows (21, as in mvr_eyes.h) from the left eye's window of COMMON_BUFFER2: what the compute shader
// makes, in double precision.
void RightCamera(const float* left, const Eyes& eyes, float out[21][4]);

// ---------------------------------------------------------------- camera check

// Render thread, frame start: reads finished checks. `wanted`: checks go on.
void CheckFrame(ID3D11DeviceContext* c, bool wanted);
// A window of eye `eye` is wanted now (in a pass of the eye's own camera, at a draw whose vertex shader reads the camera).
bool CheckWants(int eye);
void CheckWindow(ID3D11DeviceContext1* c, int eye, ID3D11Buffer* window, UINT first, UINT num);
const char* CameraWhy();  // null: the latest check was good

struct CheckState {
    uint64_t good = 0, bad = 0, lost = 0;
    float viewMax = 0, moveMax = 0, projMax = 0;  // the largest differences: rotation, metres, projection
};
CheckState CheckGet();

std::string Describe();  // for the stats line: shaders and checks
void ResetFault();       // the setting goes on again: a bad check or a fault no longer counts
const char* FaultWhy();  // null: no exception in this module
void Release();          // the device's objects go (a new device, VR_Shutdown)

// The smoke test: whether shaders are made at once instead of by the worker.
void TestSync(bool on);
void TestAhead(bool on);  // MakeAhead does nothing (nor with TestSync)
size_t TestAheadLeft();   // shaders not queued or not made yet
void TestMakeFault();  // an exception in the next shader that is made

}  // namespace qvfr::fourviews
