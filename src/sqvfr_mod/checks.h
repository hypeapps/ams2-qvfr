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

// The full path of a loaded openvr_api.dll that is the standalone proxy, or empty when there is none.
std::wstring FindStandaloneProxy();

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
