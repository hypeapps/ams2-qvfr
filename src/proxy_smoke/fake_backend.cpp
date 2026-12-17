// Stand-in backend for qvfr_proxy_smoke --passthrough: an openvr_api.dll whose VR_Init succeeds without SteamVR or an
// OpenXR runtime and whose interfaces are known addresses. Its interfaces have no methods: the proxy may hand them to the
// game, never call them.
#include <windows.h>

namespace {

char g_system[64], g_compositor[64], g_overlay[64], g_generic[64];
int g_inits = 0, g_shutdowns = 0;

}  // namespace

extern "C" {

__declspec(dllexport) void* VR_Init(int* error, int) {
    ++g_inits;
    if (error) *error = 0;
    return g_system;
}
__declspec(dllexport) void VR_Shutdown() { ++g_shutdowns; }
__declspec(dllexport) bool VR_IsHmdPresent() { return true; }
__declspec(dllexport) bool VR_IsRuntimeInstalled() { return true; }
__declspec(dllexport) void* VR_GetGenericInterface(const char*, int* error) {
    if (error) *error = 0;
    return g_generic;
}
__declspec(dllexport) const char* VR_GetVRInitErrorAsSymbol(int) { return "VRInitError_None"; }
__declspec(dllexport) const char* VR_GetVRInitErrorAsEnglishDescription(int) { return "No Error (0)"; }
__declspec(dllexport) const char* VR_GetStringForHmdError(int) { return "No Error (0)"; }
__declspec(dllexport) void* VRSystem() { return g_system; }
__declspec(dllexport) void* VRCompositor() { return g_compositor; }
__declspec(dllexport) void* VROverlay() { return g_overlay; }

// For the test: what VR_GetGenericInterface hands out, how often the proxy called VR_Init and VR_Shutdown.
__declspec(dllexport) void* fake_backend_generic() { return g_generic; }
__declspec(dllexport) int fake_backend_inits() { return g_inits; }
__declspec(dllexport) int fake_backend_shutdowns() { return g_shutdowns; }

}  // extern "C"

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
