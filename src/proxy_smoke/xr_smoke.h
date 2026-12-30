// OpenXR path tests of qvfr_proxy_smoke (M8.1): --xr-layer and --openxr-path; --framegen.
#pragma once

#include <openvr.h>  // VR_CALLTYPE

#include <filesystem>

namespace fs = std::filesystem;

int RunXrLayer(const fs::path& dll, const fs::path& home);
int RunOpenXrPath(const fs::path& dll, const fs::path& home);
// --passthrough: each case in a process of its own (the proxy decides when it loads), `name` empty runs them all.
int RunPassthrough(const fs::path& dll, const fs::path& fakeBackend, const fs::path& home, const char* name);
int RunXrGazeLayers(const fs::path& home);  // xr_order_smoke.cpp
int RunGazeSync();                          // gaze_sync_smoke.cpp
int RunGazeThread();                        // gaze_thread_smoke.cpp
int RunCpuIsolation();                      // cpu_isolation_smoke.cpp
int RunFramegen();                          // framegen_smoke.cpp
// `anyDll` stands in for VectorXR's layer.
int RunXrFramegen(const fs::path& dll, const fs::path& anyDll, const fs::path& home);
