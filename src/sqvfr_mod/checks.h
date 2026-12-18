// Process checks of the Sim-QVFR mod: the standalone proxy in the process, and the game exe's hash.
#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace sqvfr_mod {

// The text the standalone proxy carries in its image: the header of its startup log line.
inline constexpr std::string_view kProxyMarker = "ams2-qvfr openvr_api.dll proxy";

// True when one of the module's readable initialised-data sections contains `text`.
bool ImageHasText(HMODULE module, std::string_view text);

// The proxy's export that says whether it passes through to OpenComposite in this process (1) or renders (0).
inline constexpr char kProxyModeExport[] = "ams2_qvfr_proxy_mode";

struct StandaloneProxy {
    std::wstring path;          // empty when no proxy is loaded
    bool passthrough = false;   // it passes through: started by Sim-QVFR's launcher, it installs nothing
};

// A loaded openvr_api.dll that is the standalone proxy, and whether it passes through. A proxy without the export is
// older than the pass-through and always renders.
StandaloneProxy FindStandaloneProxy();

struct FileHash {
    bool ok = false;
    std::string sha256;  // lowercase hex
    uint64_t size = 0;
    std::string error;   // what failed, when !ok
};

// SHA-256 of a file, read in 1 MiB blocks.
FileHash HashFile(const std::wstring& path);

// UTF-16 to UTF-8.
std::string Utf8(std::wstring_view text);

}  // namespace sqvfr_mod
