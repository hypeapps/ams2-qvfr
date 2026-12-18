// The Sim-QVFR mod's entry: the Sim-QVFR core loads sim-qvfr-ams2-qvfr.dll in AMS2AVX.exe when the game reaches OpenXR
// (through OpenComposite) and calls sqvfr_mod_entry. No quad views yet: has_qvfr answers 0, so the game renders as
// without Sim-QVFR, and instance_created writes one line into the core's session log.
//
// The standalone release's proxy (x64\openvr_api.dll) and this mod must not run together: with the proxy loaded, the
// mod stays off and says so.
#include <windows.h>

#include <cstring>
#include <string>

#include "checks.h"
#include "mod.hpp"

#ifndef QVFR_MOD_VERSION
#error QVFR_MOD_VERSION (the project's version) comes from CMake
#endif
#ifndef QVFR_SQVFR_SDK_VERSION
#error QVFR_SQVFR_SDK_VERSION (the Sim-QVFR SDK's version) comes from CMake
#endif

namespace {

constexpr char kGameId[] = "ams2";

class Ams2Qvfr final : public sqvfr::Mod {
public:
    // Checked once, at the entry: the proxy, when present, loaded OpenComposite and so came before OpenXR.
    explicit Ams2Qvfr(const SqvfrHost* host) : host_(host), proxy_(sqvfr_mod::FindStandaloneProxy()) {}

    int32_t has_qvfr() override { return 0; }

    void instance_created(const wchar_t*, const wchar_t* mode) override {
        std::wstring exe(32768, L'\0');
        exe.resize(GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size())));
        const size_t slash = exe.find_last_of(L"\\/");
        const std::string exeName = sqvfr_mod::Utf8(slash == std::wstring::npos ? exe : exe.substr(slash + 1));
        const sqvfr_mod::FileHash hash = sqvfr_mod::HashFile(exe);

        std::string line = "ams2-qvfr " QVFR_MOD_VERSION " (Sim-QVFR SDK " QVFR_SQVFR_SDK_VERSION "): " + exeName;
        line += hash.ok ? " SHA256 " + hash.sha256 + " (" + std::to_string(hash.size) + " B)"
                        : " SHA256 unknown (" + hash.error + ")";
        if (!proxy_.empty()) {
            line += "; off: the standalone AMS2 QVFR proxy is loaded (" + sqvfr_mod::Utf8(proxy_) +
                    "), so this mod does nothing in this launch. Put OpenComposite in x64\\openvr_api.dll to use it";
        } else {
            line += "; standing by: no quad views in this version";
        }
        line += " (core QVFR mode " + (mode && *mode ? sqvfr_mod::Utf8(mode) : std::string("unknown")) + ")";
        host_->log(SQVFR_LOG_INFO, line.c_str());
    }

private:
    const SqvfrHost* host_;
    const std::wstring proxy_;
};

}  // namespace

extern "C" __declspec(dllexport) const SqvfrMod* sqvfr_mod_entry(const SqvfrHost* host) {
    if (!host || host->abi != SQVFR_ABI_VERSION || !host->log)
        return nullptr;
    if (!host->gameId || std::strcmp(host->gameId, kGameId) != 0) {
        const std::string line = std::string("ams2-qvfr: refused: this process is the game '") +
                                 (host->gameId ? host->gameId : "") + "', the mod serves 'ams2' only";
        host->log(SQVFR_LOG_INFO, line.c_str());
        return nullptr;
    }
    static Ams2Qvfr mod(host);
    static const SqvfrMod table = sqvfr::mod_table(mod, kGameId);
    return &table;
}
