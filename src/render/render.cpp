#include "render.h"

#include "context_hooks.h"
#include "dlaa.h"
#include "far_plane.h"
#include "framegen_source.h"
#include "gpu.h"
#include "live_track_mesh.h"
#include "probe.h"
#include "samplers.h"
#include "sr.h"

namespace qvfr::render {

namespace {

ID3D11Device* g_pendingDevice = nullptr;  // referenced: given before the game draws its eyes (OnDevice)
bool g_inputsSubmitted = false;           // SubmitInputs ran in this frame

}  // namespace

quad::InstallResult Install(const quad::Composer& composer) {
    samplers::Install();  // [debug] sampler_log; guards itself
    ltmesh::Install();    // [debug] live_track_fix; guards itself
    probe::Install();     // [quad] mode=probe; guards itself
    quad::InstallResult res = quad::Install(composer);  // [quad] mode=quad; guards itself
    dlaa::Install();      // [dlaa] mode=dlaa; guards itself
    if (fgsource::NeedsEngineHooks()) dlaa::InstallCapture();
    sr::Install();        // [dlaa] mode=dlss in stereo; guards itself
    return res;
}

void Shutdown() {
    probe::Shutdown();
    quad::Shutdown();
    sr::Shutdown();         // clones back before DLSS goes
    fgsource::Shutdown();
    dlaa::Shutdown();       // before the device reference goes
}

void BeginFrame(bool generatorWants, const quad::FrameInputs& in) {
    if (g_pendingDevice && quad::EyeOutputSeen()) {
        gpu::OnDevice(g_pendingDevice);
        g_pendingDevice->Release();
        g_pendingDevice = nullptr;
        quad::OnDevice();
    }
    ctxhooks::Follow(gpu::Context());  // before the modules use their D3D11 hooks in this frame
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

void OnDevice(void* device) {
    if (!device) {
        if (g_pendingDevice) g_pendingDevice->Release();
        g_pendingDevice = nullptr;
        quad::ReleaseDeviceObjects();
        return;
    }
    if (gpu::Context()) {  // a later session: the device is known (or replaced) at once
        gpu::OnDevice(device);
        quad::OnDevice();
        return;
    }
    // The first device waits for the eye groups' first eye target, as the standalone proxy's first Submit: the modules'
    // D3D11 hooks (clones, MVR) then start on the track's frames, not on a menu's.
    if (g_pendingDevice) return;
    if (FAILED(static_cast<IUnknown*>(device)->QueryInterface(__uuidof(ID3D11Device), (void**)&g_pendingDevice)))
        g_pendingDevice = nullptr;
    quad::WatchEyeOutputs(device);
}

void EndFrame() {
    gpu::FrameEnd();
    if (!g_inputsSubmitted) fgsource::OnSubmit();
    g_inputsSubmitted = false;
}

void SubmitInputs() {
    if (g_inputsSubmitted) return;
    g_inputsSubmitted = true;
    fgsource::OnSubmit();
}

void AfterEye(int eye) { probe::OnSubmitEnd(eye); }

}  // namespace qvfr::render
