// What stands behind the proxy (M8, [runtime]): the Valve openvr_api.dll (path=openvr) or OpenComposite (path=openxr).
// On the OpenXR path the proxy also prepares the process environment for OpenComposite's built-in OpenXR loader before
// the DLL is loaded: our API layer (a manifest that points at the proxy DLL itself) and optionally the runtime.
#pragma once

#include <windows.h>

#include <string>

namespace qvfr::runtime {

// Pass-through: Sim-QVFR's launcher started the game (SIM_QVFR_INI), so the Sim-QVFR mod renders this launch. The proxy
// then loads OpenComposite whatever [runtime] path says, installs nothing and hands the game the backend's own interfaces.
// Decided once, when the proxy loads: the core sets SIM_QVFR_INI itself later in some launches, which must not change it.
void DecidePassthrough();
bool Passthrough();

// After LoadConfig, before the backend is loaded. Returns the backend's full path (empty = could not build one).
std::wstring Prepare(HMODULE self);
// Startup log: backend, environment set for the loader, OpenXR implicit layers in the registry (with their state).
void LogStartup();
bool OpenXrPath();  // path=openxr was prepared
bool MovedLayerHasGaze();  // a layer moved below ours lists XR_EXT_eye_gaze_interaction in its manifest
// Around the backend's VR_Init on the OpenXR path: the debug output of the loader, OpenComposite and the layers goes to
// the log, and a failed start after moving layers is reported.
void BeginBackendInit();
void EndBackendInit(bool started);

}  // namespace qvfr::runtime
