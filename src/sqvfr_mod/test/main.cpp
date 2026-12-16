// Test of the Sim-QVFR mod without the game or Sim-QVFR: loads sim-qvfr-ams2-qvfr.dll, calls sqvfr_mod_entry with a
// stand-in host and checks the table and the instance_created log line. Each case runs in a process of its own (this
// exe started again with --case), since the mod checks for the proxy once per process:
//   alone          the mod alone: entry refusals, then quad views with a fixed focus
//   proxy          the standalone proxy (build/bin/<Config>/proxy/openvr_api.dll) loaded first: the mod says it is off
//   opencomposite  OpenComposite's openvr_api.dll loaded first: the same as alone (skipped without vulkan-1.dll)
// --mod <dll> tests another build of the mod (the Debug one) than the DLL of this build's configuration.
// Exit code 0 when every case passes.
#include <windows.h>

#include <cctype>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <string>
#include <vector>

#include "mod_api.h"

namespace {

std::vector<std::string> g_lines;
int g_failures = 0;
constexpr int kCaseSkipped = 3;

void Check(bool ok, const char* what) {
    std::printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
        ++g_failures;
}

void HostLog(int32_t, const char* message) {
    g_lines.emplace_back(message ? message : "");
    std::printf("  log: %s\n", message ? message : "(null)");
}
int32_t HostDebugOff() { return 0; }
const wchar_t* HostEmptyPath() { return L""; }
int32_t HostNoSetting(const SqvfrHost*, const char*, char*, uint32_t) { return -1; }

SqvfrHost MakeHost(const char* gameId) {
    SqvfrHost host = {};
    host.size = sizeof(SqvfrHost);
    host.abi = SQVFR_ABI_VERSION;
    host.gameId = gameId;
    host.modId = "ams2-qvfr";
    host.log = HostLog;
    host.log_debug_on = HostDebugOff;
    host.ini_path = HostEmptyPath;
    host.log_dir = HostEmptyPath;
    host.captures_dir = HostEmptyPath;
    host.core_dir = HostEmptyPath;
    host.mod_setting = HostNoSetting;
    return host;
}

bool Contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

// " SHA256 " followed by 64 lowercase hex digits and " (<size> B)".
bool HasExeHash(const std::string& line, uint64_t exeSize) {
    const size_t at = line.find(" SHA256 ");
    if (at == std::string::npos || line.size() < at + 8 + 64)
        return false;
    for (size_t i = at + 8; i < at + 8 + 64; ++i)
        if (!std::isxdigit(static_cast<unsigned char>(line[i])) || std::isupper(static_cast<unsigned char>(line[i])))
            return false;
    const std::string size = " (" + std::to_string(exeSize) + " B)";
    return line.compare(at + 8 + 64, size.size(), size) == 0;
}

// CMake's paths have forward slashes; LoadLibraryW wants backslashes.
std::wstring WindowsPath(const wchar_t* path) {
    std::wstring out(path);
    for (wchar_t& c : out)
        if (c == L'/')
            c = L'\\';
    return out;
}

std::wstring SelfPath() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return path;
}

int RunCase(const std::string& name, const std::wstring& modDll) {
    std::printf("case %s\n", name.c_str());
    if (name == "proxy" || name == "opencomposite") {
        const std::wstring dll =
            WindowsPath(name == "proxy" ? L"" QVFR_TEST_PROXY_DLL : L"" QVFR_TEST_OPENCOMPOSITE_DLL);
        HMODULE loaded = LoadLibraryW(dll.c_str());
        const DWORD error = loaded ? 0 : GetLastError();
        std::printf("  loaded %ls: %s (error %lu)\n", dll.c_str(), loaded ? "yes" : "no", error);
        // OpenComposite imports vulkan-1.dll, which machines without a GPU driver (CI runners) don't have.
        if (!loaded && name == "opencomposite" && error == ERROR_MOD_NOT_FOUND &&
            GetFileAttributesW(dll.c_str()) != INVALID_FILE_ATTRIBUTES && !LoadLibraryW(L"vulkan-1.dll")) {
            std::printf("  skipped: no vulkan-1.dll on this machine\n");
            return kCaseSkipped;
        }
        if (!loaded)
            return 2;
    } else if (name != "alone") {
        std::printf("  unknown case\n");
        return 2;
    }

    HMODULE mod = LoadLibraryW(modDll.c_str());
    if (!mod) {
        std::printf("  FAIL: can't load %ls (error %lu)\n", modDll.c_str(), GetLastError());
        return 1;
    }
    using Entry = const SqvfrMod* (*)(const SqvfrHost*);
    const auto entry = reinterpret_cast<Entry>(GetProcAddress(mod, "sqvfr_mod_entry"));
    Check(entry != nullptr, "sqvfr_mod_entry exported");
    if (!entry)
        return 1;

    if (name == "alone") {
        Check(entry(nullptr) == nullptr, "no host: refused");
        SqvfrHost otherAbi = MakeHost("ams2");
        otherAbi.abi = SQVFR_ABI_VERSION + 1;
        Check(entry(&otherAbi) == nullptr, "another ABI: refused");
        SqvfrHost otherGame = MakeHost("acc");
        const size_t before = g_lines.size();
        Check(entry(&otherGame) == nullptr, "another game: refused");
        Check(g_lines.size() == before + 1 && Contains(g_lines.back(), "refused") && Contains(g_lines.back(), "'acc'"),
              "another game: one log line saying why");
    }

    static SqvfrHost host = MakeHost("ams2");
    const SqvfrMod* table = entry(&host);
    Check(table != nullptr, "ams2: a table");
    if (!table)
        return 1;
    Check(table->size == sizeof(SqvfrMod) && table->abi == SQVFR_ABI_VERSION, "table: size and ABI of this SDK");
    Check(table->gameId && std::strcmp(table->gameId, "ams2") == 0, "table: gameId ams2");
    Check(table->has_qvfr && table->has_qvfr(table->self) == 1, "has_qvfr answers 1 (also with the proxy: its start says why not)");
    auto answers = [&](int32_t (*query)(void*), int32_t want) { return query && query(table->self) == want; };
    Check(answers(table->qvfr_composable, 0) && answers(table->qvfr_compose_d3d11, 1),
          "composed by the core's D3D11 compositor");
    Check(answers(table->qvfr_separate_views, 1) && answers(table->qvfr_focus_own_targets, 1) &&
              answers(table->qvfr_eye_columns, 0),
          "separate views, the focus views in the mod's own textures");
    Check(answers(table->qvfr_live_resolution, 0) && answers(table->qvfr_focus_dlss, 0) &&
              answers(table->defer_swapchain_destroy, 0),
          "no live resolution, no focus DLSS, swapchains destroyed as the game does");
    Check(entry(&host) == table, "a second entry call: the same table");

    const size_t before = g_lines.size();
    Check(table->instance_created != nullptr, "instance_created set");
    if (table->instance_created)
        table->instance_created(table->self, L"", L"off");
    Check(g_lines.size() == before + 1, "instance_created: one log line");
    if (g_lines.size() != before + 1)
        return 1;
    const std::string& line = g_lines.back();
    Check(line.rfind("ams2-qvfr " QVFR_MOD_VERSION " (Sim-QVFR SDK ", 0) == 0, "line: name and version first");
    std::error_code ec;
    const uint64_t exeSize = std::filesystem::file_size(SelfPath(), ec);
    Check(!ec && HasExeHash(line, exeSize), "line: the exe's SHA256 and size");
    Check(Contains(line, "(core QVFR mode off)"), "line: the core's mode");
    if (name == "proxy") {
        Check(Contains(line, "; off: the standalone AMS2 QVFR proxy is loaded (") && Contains(line, "openvr_api.dll)"),
              "line: off, the proxy named");
        Check(!Contains(line, "fixed focus"), "line: no quad views");
    } else {
        Check(Contains(line, "; quad views with a fixed focus"), "line: quad views with a fixed focus");
        Check(!Contains(line, "proxy"), "line: no proxy");
    }
    return g_failures ? 1 : 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring modDll = WindowsPath(L"" QVFR_TEST_MOD_DLL);
    std::wstring caseName;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (std::wcscmp(argv[i], L"--mod") == 0) {
            modDll = WindowsPath(argv[i + 1]);
        } else if (std::wcscmp(argv[i], L"--case") == 0) {
            caseName = argv[i + 1];
        } else {
            std::printf("usage: qvfr_sqvfr_mod_test [--mod <sim-qvfr-ams2-qvfr.dll>]\n");
            return 2;
        }
    }
    if (!caseName.empty()) {
        std::string name;
        for (wchar_t c : caseName)
            name += static_cast<char>(c);
        return RunCase(name, modDll);
    }

    std::printf("mod: %ls\n", modDll.c_str());
    int failed = 0;
    for (const wchar_t* name : {L"alone", L"proxy", L"opencomposite"}) {
        std::wstring command = L"\"" + SelfPath() + L"\" --mod \"" + modDll + L"\" --case " + name;
        STARTUPINFOW si = {sizeof(si)};
        PROCESS_INFORMATION pi = {};
        std::fflush(stdout);
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
            std::printf("case %ls: can't start (error %lu)\n", name, GetLastError());
            ++failed;
            continue;
        }
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        std::printf("case %ls: %s\n", name, code == 0 ? "PASS" : code == kCaseSkipped ? "SKIPPED" : "FAIL");
        if (code != 0 && code != kCaseSkipped)
            ++failed;
    }
    std::printf(failed ? "qvfr_sqvfr_mod_test: %d case(s) FAILED\n" : "qvfr_sqvfr_mod_test: PASS\n", failed);
    return failed ? 1 : 0;
}
