// Diagnosis for drawing the right eye in the left eye's passes: how the constants of the two eyes differ in one frame.
//
// [debug] eye_constants=N (live, 0 = off) probes one frame every N seconds. In the probed frame every draw of
// CPhase1Render, CPhase3Render and CForwardRender of outer L and outer R is noted with its shaders and the windows of the
// constant buffer slots 0..2 and 9..13 (vertex and pixel shader); the windows are copied at the end of each task and read
// some frames later. The k-th draw of a task in the left eye is compared with the k-th in the right eye. The log says:
// - whether both eyes draw the same list;
// - per slot, which fields hold other values in the right eye (slot 12 is COMMON_BUFFER2, slot 13 COMMON_BUFFER1);
// - whether the right eye's worldView is the left one's times one matrix E of the frame (E = view_L^-1 * view_R), and
//   how far the right eye's vertices move, in pixels, when the matrices are made that way (position from worldView) or
//   from the left eye's clip position with one matrix (position from clip);
// - the same looking only at the constants the shaders read, for shaders made while eye_constants was on (so set it before
//   the game starts): draws are paired by shaders, arguments and those constants, wherever they are in the list. A draw
//   without a pair has a constant the right eye does not get from the left one; its shaders and constants are listed;
// - whether all draws of a task use one camera;
// - how far the vertices move with the matrices the shader patch for both eyes uses (dxbc::MakeEyeMatrices).
// A probed frame takes some milliseconds longer; the other frames nothing.
#pragma once

#include <d3d11.h>

#include <cstdint>

namespace qvfr::eyeconsts {

// Render thread, frame start: the reports of a probed frame, the next one armed.
void OnFrameStart(ID3D11DeviceContext* imm);
// This frame is probed (tasks and draws are to be noted).
bool Probing();
// Render thread, around the Execute of a task of outer L (eye 0) or outer R (1); other tasks are ignored.
void TaskBegin(int eye, const char* name);
void TaskEnd();
// Any thread: a shader made by the game, `code` its own bytecode.
void NoteShader(const void* shader, const void* code, size_t len, bool test = false);
// From drawprobe::OnDraw.
void OnDraw(ID3D11DeviceContext* c, const char* draw, UINT count, UINT start);
void Shutdown();

// The result of the latest report, all tasks together.
struct Result {
    int reports = 0;
    size_t pairs = 0, unpaired = 0;        // draws
    size_t cameraFields = 0, otherFields = 0;  // vertex shader slot 12: fields that differ
    size_t worldDiffers = 0;               // pairs whose object matrix differs between the eyes
    size_t worldViews = 0;                 // pairs with worldView written
    double worldViewError = 0;             // largest error of worldView_L * E, in metres
    double pixelsView = 0, pixelsClip = 0; // largest move of a vertex, position from worldView and from clip
    double eSpread = 0;                    // largest difference between the E of two draws
    size_t readPairs = 0, readMoved = 0;   // draws equal in what their shaders read, of them at another place in the list
    size_t readAlone = 0;                  // left eye draws without a pair
    size_t cameras = 0;                    // cameras a task's draws use, the most of any task
    double pixelsPatch = 0;                // largest move of a vertex with the shader patch's matrices
};
// Smoke test: `c` in place of the game's context, a probed frame now; the report at once.
void TestArm(ID3D11DeviceContext* c);
Result TestReport();

}  // namespace qvfr::eyeconsts
