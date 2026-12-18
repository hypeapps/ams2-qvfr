#include "render.h"

#include "dlaa.h"
#include "far_plane.h"
#include "framegen_source.h"
#include "gpu.h"
#include "hooks.h"
#include "live_track_mesh.h"
#include "probe.h"
#include "samplers.h"
#include "sr.h"

namespace qvfr::render {

void Install(const quad::Composer& composer) {
    samplers::Install();  // [debug] sampler_log; guards itself
    ltmesh::Install();    // [debug] live_track_fix; guards itself
    probe::Install();     // [quad] mode=probe; guards itself
    quad::Install(composer);  // [quad] mode=quad; guards itself
    dlaa::Install();      // [dlaa] mode=dlaa; guards itself
    if (fgsource::NeedsEngineHooks()) dlaa::InstallCapture();
    sr::Install();        // [dlaa] mode=dlss in stereo; guards itself
}

void Shutdown() {
    probe::Shutdown();
    quad::Shutdown();
    hooks::SessionEnded();  // no crash: an unverified build keeps its chance
    sr::Shutdown();         // clones back before DLSS goes
    fgsource::Shutdown();
    dlaa::Shutdown();       // before the device reference goes
}

void BeginFrame(bool generatorWants, const quad::FrameInputs& in) {
    probe::OnFrameStart();
    // DLAA's hotkey first: quad's frame start puts the DLSS SR scene sets in only for a frame in which DLSS runs
    // (else the switch's frame has scene sets without DLSS, or DLSS without them: DLAA at the eye size).
    dlaa::OnFrameStart();
    fgsource::OnFrameStart(generatorWants);
    farplane::OnFrameStart(gpu::Context(), gpu::Generation());
    quad::OnFrameStart(in);
    sr::OnFrameStart(dlaa::SrWanted());
}

void OnEyeImage(int eye, bool d3d11, void* tex) {
    // The game's device, checked at every Submit (guards itself, also after a diagnostics fault).
    if (d3d11) gpu::OnSubmitTexture(tex);
    probe::OnSubmitBegin(eye, d3d11, tex);
    quad::OnSubmitBegin(eye, d3d11 ? tex : nullptr);
    if (d3d11) sr::OnSubmit(eye, tex);  // DLSS SR shot
}

void EndFrame() {
    gpu::FrameEnd();
    fgsource::OnSubmit();
}

void AfterEye(int eye) { probe::OnSubmitEnd(eye); }

}  // namespace qvfr::render
