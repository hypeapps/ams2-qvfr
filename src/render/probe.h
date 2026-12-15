// M4.1 probe ([quad] mode=probe): logging hooks in the engine task graph (AMS2AVX.exe) and in the D3D11 immediate
// context. Answers what the focus groups need: in which order and on which threads the eye tasks run, whether their
// draws reach the immediate context between CBeginEye and CEndEye, which texture is a view's output, what the render
// context holds per view. The image does not change.
#pragma once

namespace qvfr::probe {

void Install();                                            // VR_Init (engine hooks); D3D11 hooks follow at the first Submit
void OnFrameStart();                                       // WaitGetPoses entry on the game's render thread
// Around the real Submit of eye 0 (left) or 1 (right): `d3d11` when the texture is a D3D11 one, `tex` its handle.
void OnSubmitBegin(int eye, bool d3d11, void* tex);
void OnSubmitEnd(int eye);
void LogStats(bool totals);
void Shutdown();                                           // VR_Shutdown

}  // namespace qvfr::probe
