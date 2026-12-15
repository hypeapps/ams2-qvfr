// What the proxy reads from the backend's IVRSystem (OpenVR 0.9.12) for the render library and the diagnostics.
#pragma once

#include <openvr.h>  // 0.9.12

#include "focus_geometry.h"

namespace qvfr::vrsystem {

// The 1:1 grid and both eye frusta for focus::Compute. Checks that GetProjectionMatrix matches the tangent formula of
// focus_geometry.h, so a replaced matrix and the focus window always agree; a size or frustum focus::Compute cannot use
// is left for it to log. `who` prefixes the log lines. False = unusable (no system, or the matrix does not match).
bool ReadViews(vr::IVRSystem* real, const char* who, focus::Views& v);
// path=openvr, after VR_Init: the headset's names from SteamVR (the Detected block) and the Pimax gaze warning.
void NoteHeadset(vr::IVRSystem* real);

}  // namespace qvfr::vrsystem
