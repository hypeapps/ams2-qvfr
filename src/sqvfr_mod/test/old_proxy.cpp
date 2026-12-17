// Stand-in for a standalone proxy older than the pass-through (0.7.x), for qvfr_sqvfr_mod_test's old-proxy case: an
// openvr_api.dll whose data carries the proxy's marker text and that has no ams2_qvfr_proxy_mode export.
#include <windows.h>

extern "C" {

const char kOldProxyHeader[] = "ams2-qvfr openvr_api.dll proxy, build of a release without the pass-through";

// Keeps the header in the image.
__declspec(dllexport) const char* VR_GetStringForHmdError(int) { return kOldProxyHeader; }

}  // extern "C"

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
