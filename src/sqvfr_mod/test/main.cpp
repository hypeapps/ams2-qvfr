// Test of the Sim-QVFR mod without the game or Sim-QVFR: loads sim-qvfr-ams2-qvfr.dll, calls sqvfr_mod_entry with a
// stand-in host and checks the table, the instance_created log line and qvfr_start's refusals. Each case runs in a
// process of its own (this exe started again with --case), since the mod checks for the proxy once per process:
//   alone          the mod alone: entry refusals, then quad views; qvfr_start refuses this exe (not
//                  AMS2: no engine) as a game build it can't run on
//   proxy          the standalone proxy (build/bin/<Config>/proxy/openvr_api.dll) loaded first, as from Steam (no
//                  SIM_QVFR_INI): it renders, so the mod answers has_qvfr 0 and says it is off, and qvfr_start, if
//                  called anyway, refuses as a game setting, naming the proxy
//   proxy-passthrough  the same proxy loaded with SIM_QVFR_INI set, as by Sim-QVFR's launcher: it passes through, so
//                  the same as alone, the proxy named in the line
//   old-proxy      a stand-in for a proxy older than the pass-through (old_proxy/openvr_api.dll: the marker, no
//                  ams2_qvfr_proxy_mode): the same as proxy
//   opencomposite  OpenComposite's openvr_api.dll loaded first: the same as alone (skipped without vulkan-1.dll)
// Before the cases, the mod's sizes and atlas layout (views.cpp, compiled in): the offer scale, the session sizes from
// the size offered, the atlas places, the image check window in the atlas, box centres, the eyes' turn, frame records.
// The cards: settings.json's entries to the render library's settings (settings.cpp, compiled in), its defaults the same
// as the mod's, and the start's log line with the stand-in host's values. The status lines' texts, the overlay badge's
// answer (status.cpp, compiled in) and the library logs kept (old_logs.cpp, compiled in). Each case runs a copy of the
// mod's DLL in a folder of its own, so that the status.json it writes there can be read: the line at instance_created at
// once, the start's a second later (the mod's thread writes it). The render library's warnings reach the core's log.
// --mod <dll> tests another build of the mod (the Debug one) than the DLL of this build's configuration.
// Exit code 0 when every case passes.
#include <windows.h>

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "gpu_times.h"
#include "mod_api.h"
#include "old_logs.h"
#include "settings.h"
#include "status.h"
#include "views.h"

#undef small  // rpcndr.h, with d3d11.h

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
// The mod's settings as the host gives them ([mod_ams2-qvfr] of sim-qvfr.ini): none unless a case sets some.
std::map<std::string, std::string> g_settings;
int32_t HostSetting(const SqvfrHost*, const char* key, char* out, uint32_t size) {
    const auto it = g_settings.find(key ? key : "");
    if (it == g_settings.end() || !out || it->second.size() + 1 > size)
        return -1;
    std::memcpy(out, it->second.c_str(), it->second.size() + 1);
    return static_cast<int32_t>(it->second.size());
}
// The library's log goes beside the core's: a folder of the test's own under %TEMP%.
const wchar_t* HostLogDir() {
    static std::wstring dir = [] {
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        return std::wstring(tmp) + L"qvfr_sqvfr_mod_test";
    }();
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir.c_str();
}
// Sim-QVFR's frame generation on for the launch (SqvfrHost::framegen_wanted).
int32_t HostFramegenWanted() { return 1; }
struct QvfrOff {
    int calls = 0;
    int32_t reason = -1;
    std::string detail;
} g_off;
int32_t HostQvfrOff(const SqvfrHost*, int32_t reason, const char* detail) {
    ++g_off.calls;
    g_off.reason = reason;
    g_off.detail = detail ? detail : "";
    std::printf("  qvfr_off(%d): %s\n", reason, g_off.detail.c_str());
    return g_off.calls == 1 ? 1 : 0;
}

SqvfrHost MakeHost(const char* gameId) {
    SqvfrHost host = {};
    host.size = sizeof(SqvfrHost);
    host.abi = SQVFR_ABI_VERSION;
    host.gameId = gameId;
    host.modId = "ams2-qvfr";
    host.log = HostLog;
    host.log_debug_on = HostDebugOff;
    host.ini_path = HostEmptyPath;
    host.log_dir = HostLogDir;
    host.captures_dir = HostEmptyPath;
    host.core_dir = HostEmptyPath;
    host.mod_setting = HostSetting;
    host.qvfr_off = HostQvfrOff;
    host.framegen_wanted = HostFramegenWanted;
    return host;
}

bool Contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

std::string ReadFile(const std::wstring& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream text;
    text << f.rdbuf();
    return text.str();
}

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
    // The proxy decides when it loads whether it passes through: Sim-QVFR's launcher sets SIM_QVFR_INI.
    const bool passthrough = name == "proxy-passthrough";
    SetEnvironmentVariableW(L"SIM_QVFR_INI", passthrough ? L"C:\\sim-qvfr\\sim-qvfr.ini" : nullptr);
    // A proxy that renders: the mod stays off.
    const bool renders = name == "proxy" || name == "old-proxy";
    if (renders || passthrough || name == "opencomposite") {
        const std::wstring dll = WindowsPath(name == "opencomposite" ? L"" QVFR_TEST_OPENCOMPOSITE_DLL
                                             : name == "old-proxy"   ? L"" QVFR_TEST_OLD_PROXY_DLL
                                                                     : L"" QVFR_TEST_PROXY_DLL);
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

    // The mod writes status.json beside its DLL: a copy in a folder of this case's own.
    const std::wstring caseDir = std::wstring(HostLogDir()) + L"\\case-" + std::wstring(name.begin(), name.end());
    CreateDirectoryW(caseDir.c_str(), nullptr);
    const std::wstring modCopy = caseDir + L"\\sim-qvfr-ams2-qvfr.dll";
    const std::wstring statusFile = caseDir + L"\\status.json";
    DeleteFileW(statusFile.c_str());
    if (!CopyFileW(modDll.c_str(), modCopy.c_str(), FALSE)) {
        std::printf("  FAIL: can't copy the mod to %ls (error %lu)\n", modCopy.c_str(), GetLastError());
        return 1;
    }
    HMODULE mod = LoadLibraryW(modCopy.c_str());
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
    Check(table->has_qvfr && table->has_qvfr(table->self) == (renders ? 0 : 1),
          renders ? "has_qvfr answers 0 (the proxy renders: the core leaves the game as without Sim-QVFR)"
                  : "has_qvfr answers 1");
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
    Check(answers(table->qvfr_multi_view, SQVFR_MULTI_VIEW_NONE), "qvfr_multi_view: none before QVFR starts");
    Check(table->qvfr_set_gaze && table->qvfr_set_fixation_aim && table->qvfr_fixation_m && table->qvfr_note_views,
          "convergence entries set (box centres, the depth's aim, the distance)");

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
    if (renders) {
        Check(Contains(line, "; off: the standalone AMS2 QVFR proxy (") && Contains(line, "openvr_api.dll) renders") &&
                  Contains(line, "update the standalone release or remove x64\\openvr_api.dll"),
              "line: off, the proxy named, what to do");
        Check(!Contains(line, "; quad views"), "line: no quad views");
    } else {
        Check(Contains(line, "; quad views, the focus where Sim-QVFR places the boxes"), "line: quad views");
        if (passthrough)
            Check(Contains(line, "; the standalone AMS2 QVFR proxy (") &&
                      Contains(line, "openvr_api.dll) passes through to OpenComposite in this launch"),
                  "line: the proxy named, passing through");
        else
            Check(!Contains(line, "proxy"), "line: no proxy");
    }

    // The Rendering card's line, written at once: the older proxy, or Sim-QVFR's start without QVFR (mode off).
    const std::string status = ReadFile(statusFile);
    std::printf("  status.json: %s", status.c_str());
    Check(Contains(status, "\"state\":\"") &&
              Contains(status, renders ? "Off: an older AMS2 QVFR standalone release in x64 renders the game itself. "
                                         "Update the standalone release or uninstall it to use this mod."
                                       : ": Sim-QVFR started the game without QVFR."),
          renders ? "status: the older proxy turns the mod off, update or uninstall it"
                  : "status: started without QVFR");

    // qvfr_start with the core's defaults: never on this exe, and the core is told why.
    Check(table->qvfr_start != nullptr && table->qvfr_offer_scale != nullptr, "qvfr_start and qvfr_offer_scale set");
    if (!table->qvfr_start || !table->qvfr_offer_scale)
        return 1;
    SqvfrLayout layout = {};
    layout.size = sizeof(layout);
    layout.outer = 0.5;
    layout.focus = layout.focusHeight = 0.35;
    Check(table->qvfr_offer_scale(table->self, &layout) == 1.0, "offer scale 1 at the core's default sizes");
    layout.outer = 0.2;
    layout.cropWidth = 0.9;
    layout.cropHeight = 0.8;
    const double cropScale = table->qvfr_offer_scale(table->self, &layout) - 0.35 / 0.16;
    Check(cropScale < 1e-9 && cropScale > -1e-9, "offer scale with the core's view crop");
    layout.outer = 0.5;
    layout.cropWidth = layout.cropHeight = 0;
    SqvfrQvfrStart start = {};
    start.size = sizeof(start);
    start.layout = &layout;
    start.focusFraction = start.focusFractionY = 0.35;
    start.ini = L"";
    // The Upscaling card as the player set it: read once at the start, named in the core's log before the engine is
    // patched (with the proxy the start refuses before it).
    g_settings = {{"upscaling", "1"}, {"focus_mode", "67"}, {"focus_preset", "m"}, {"periphery_preset", "f"}};
    const size_t beforeStart = g_lines.size();
    Check(table->qvfr_start(table->self, &start) == 0, "qvfr_start: refused");
    bool cardLine = false;
    for (size_t i = beforeStart; i < g_lines.size(); ++i)
        cardLine |= g_lines[i] == "ams2-qvfr: upscaling on: NVIDIA DLSS, periphery DLAA preset F, focus Quality (67%) "
                                  "preset M; it replaces the game's TAA when TAA is on in the game";
    Check(cardLine == !renders, renders ? "qvfr_start: no upscaling line with the proxy"
                                        : "qvfr_start: the Upscaling card's values in the core's log");
    bool framegenLine = false;
    for (size_t i = beforeStart; i < g_lines.size(); ++i)
        framegenLine |= Contains(g_lines[i], "ams2-qvfr: frame generation: Sim-QVFR's 2x asks for the views' motion vectors");
    Check(framegenLine == !renders, renders ? "qvfr_start: no frame generation line with the proxy"
                                            : "qvfr_start: frame generation asked for: said in the log");
    // Frame generation: no vectors to report and no views to hand over without a running start.
    Check(table->framegen_caps && table->framegen_view, "frame generation entries set");
    if (table->framegen_caps && table->framegen_view) {
        SqvfrFramegenCaps caps = {};
        caps.size = sizeof(caps);
        caps.vectors = caps.depth = caps.uiMask = caps.focusVectors = -1;
        table->framegen_caps(table->self, &caps);
        Check(caps.vectors == 0 && caps.depth == 0 && caps.uiMask == 0 && caps.focusVectors == 0,
              "framegen_caps: nothing delivered before a frame with vectors");
        SqvfrFramegenView fv = {};
        fv.size = sizeof(fv);
        bool none = true;
        for (int v = -1; v <= 4; ++v)
            none &= table->framegen_view(table->self, v, &fv) == 0;
        Check(none, "framegen_view: no view's inputs without a running start");
    }
    g_settings.clear();
    int32_t render[2] = {-1, -1}, output[2] = {-1, -1};
    Check(table->qvfr_target_sizes != nullptr, "qvfr_target_sizes set");
    if (table->qvfr_target_sizes)
        table->qvfr_target_sizes(table->self, render, output);
    Check(render[0] == 0 && render[1] == 0 && output[0] == 0 && output[1] == 0, "refused: target sizes 0");
    Check(g_off.calls == 1, "qvfr_start: one qvfr_off");
    if (renders) {
        Check(g_off.reason == SQVFR_QVFR_OFF_GAME_SETTING && Contains(g_off.detail, "standalone AMS2 QVFR proxy") &&
                  Contains(g_off.detail, "openvr_api.dll"),
              "qvfr_off: a game setting, the proxy named");
    } else {
        Check(g_off.reason == SQVFR_QVFR_OFF_GAME_BUILD && Contains(g_off.detail, "can't run on this game build"),
              "qvfr_off: a game build the mod can't run on");
    }
    // The library's warning about this exe (not a known AMS2 build) in the core's log; the line a second later.
    bool echoed = false;
    for (size_t i = beforeStart; i < g_lines.size(); ++i)
        echoed |= g_lines[i].rfind("ams2-qvfr: render library: WARNING: ", 0) == 0;
    Check(echoed == !renders, renders ? "no render library lines with the proxy"
                                      : "the render library's warning in the core's log");
    Sleep(1500);
    const std::string later = ReadFile(statusFile);
    std::printf("  status.json: %s", later.c_str());
    Check(Contains(later, renders ? "Off: an older AMS2 QVFR standalone release"
                                  : ": this AMS2 build is new to this mod version. Check for a mod update."),
          renders ? "status a second later: still the older proxy" : "status a second later: a game build it doesn't know");
    Check(answers(table->qvfr_multi_view, SQVFR_MULTI_VIEW_NONE), "qvfr_multi_view: none after a refused start");

    // After a refused start the convergence entries do nothing: no boxes moved, no distance.
    const float tan[2][2] = {{0.1f, 0}, {-0.1f, 0}};
    const int32_t valid[2] = {1, 1};
    table->qvfr_set_fixation_aim(table->self, tan[0], 1);
    table->qvfr_set_gaze(table->self, tan, valid, 0);
    Check(table->qvfr_fixation_m(table->self) == 0.0, "refused: qvfr_fixation_m answers 0 (parallel boxes)");
    return g_failures ? 1 : 0;
}

bool Near(double a, double b, double eps = 1e-6) { return a - b < eps && b - a < eps; }

// The mod's maths (views.cpp) without the DLL.
int RunMaths() {
    std::printf("maths\n");
    using namespace sqvfr_mod;
    Check(OfferScale(0.5, 0.35, 0.35) == 1.0, "offer scale: focus smaller than outer: 1");
    Check(Near(OfferScale(0.25, 1.4 * 0.4, 1.4 * 0.4), 2.24), "offer scale: the user's settings (25%, 140% x 40%): 2.24");
    Check(Near(OfferScale(0.5, 0.35, 0.7), 1.4), "offer scale: the larger axis decides");
    Check(OfferScale(0, 1, 1) == 1.0 && OfferScale(0.01, 1, 1) < 16, "offer scale: within (0, 16)");

    // The default sizes on the Dream Air: native 6036 x 5056, outer 50%, focus 35%.
    SessionSizes s = SizesFromOffer(3018, 2528, 0.5, 0.35, 0.35, 1.0);
    Check(s.ok && s.nativeW == 6036 && s.nativeH == 5056, "sizes: the native eye from the size offered");
    Check(s.gameW == 3018 && s.gameH == 2528 && s.outerW == 3018 && s.outerH == 2528, "sizes: outer at the game's size");
    Check(s.focusW == 2113 && s.focusH == 1770, "sizes: focus at 35% of native");
    // The user's core settings: outer 25%, focus 140% x 40% (0.56), offer scale 2.24: the game at 0.56 of native.
    const uint32_t gw = 3380, gh = 2831;
    s = SizesFromOffer(gw, gh, 0.25, 0.56, 0.56, 2.24);
    Check(s.ok && s.gameW == gw && s.gameH == gh, "sizes: the game's targets are the size offered");
    Check(s.nativeW == 6036 && s.nativeH == 5055, "sizes: native back from outer x scale");
    Check(s.outerW == 1509 && s.outerH == 1264 && s.focusW == gw && s.focusH == gh,
          "sizes: outer smaller, focus at the game's size");
    // The user's box 40% x 35% at 140%: focus 0.56 x 0.49, the game 0.56 x 0.56; focus takes the game's size (fewer
    // pixels to add than outer) so that only outer renders in clones.
    s = SizesFromOffer(gw, gh, 0.25, 0.56, 0.49, 2.24);
    Check(s.focusW == gw && s.focusH == gh && s.outerW == 1509 && std::strcmp(s.grown, "focus") == 0,
          "sizes: focus shorter than the game: grown to it, outer alone in clones");
    // A flat focus box (0.6 x 0.2 at outer 0.5): outer has fewer pixels to add.
    s = SizesFromOffer(3622, 3034, 0.5, 0.6, 0.2, 1.2);
    Check(s.outerW == 3622 && s.outerH == 3034 && s.focusH < 3034 && std::strcmp(s.grown, "outer") == 0,
          "sizes: a flat focus box: outer grown to the game's size");
    Check(std::strcmp(SizesFromOffer(3018, 2528, 0.5, 0.35, 0.35, 1.0).grown, "") == 0, "sizes: outer at the game's size: nothing grown");
    Check(!SizesFromOffer(0, 0, 0.5, 0.35, 0.35, 1).ok && !SizesFromOffer(100, 100, 0, 0.35, 0.35, 1).ok,
          "sizes: nothing offered or no layout: unusable");
    Check(s.gridW == s.nativeW && s.gridH == s.nativeH && !s.bothInClones, "sizes: without a crop the grid is the native eye");

    // The view crop (SqvfrLayout cropWidth / cropHeight). The user's settings: native 6034 x 5054, outer 20%, focus 35%.
    Check(!Crop{}.On() && !Crop{0, 1.5}.On() && Crop{0.9, 1}.On(), "crop: on only with a kept share below 1");
    Check(Near(OfferScale(0.2, 0.35, 0.35), 1.75) && Near(OfferScale(0.2, 0.35, 0.35, {1, 1}), 1.75),
          "offer scale: no crop as before");
    // top 15, bottom 5, outer 10, inner 0: 90% x 80% kept.
    const Crop cropA{0.9, 0.8};
    Check(Near(OfferScale(0.2, 0.35, 0.35, cropA), 0.35 / 0.16), "offer scale: the crop's tighter axis decides");
    s = SizesFromOffer(2375, 1768, 0.2, 0.35, 0.35, 0.35 / 0.16, cropA);
    Check(s.ok && s.gameW == 2375 && s.gameH == 1768, "crop: the game's targets are the size offered");
    Check(s.nativeW == 6032 && s.nativeH == 5051, "crop: the native eye from the offer and the kept share");
    Check(s.gridW == 5429 && s.gridH == 4041, "crop: the 1:1 grid is the native eye's pixels over the cropped view");
    Check(s.outerW == 1086 && s.outerH == 808, "crop: outer at its density over the cropped view");
    Check(s.focusW == 2111 && s.focusH == 1768, "crop: focus as without the crop");
    Check(s.bothInClones && std::strcmp(s.grown, "") == 0, "crop: the targets wider than focus: both in clones");
    // Without the crop's sizes (the mod before the crop) the focus views lost the kept share of their density.
    const SessionSizes old = SizesFromOffer(1900, 1415, 0.2, 0.35, 0.35, 1.75);
    Check(old.focusW < 1901 && old.focusH < 1416 && s.focusW > old.focusW + 200, "crop: focus keeps its size");
    // top 10, bottom 10: growing focus to 2639 x 1768 would add 0.93 MP to save 0.24 MP of outer.
    s = SizesFromOffer(2639, 1768, 0.2, 0.35, 0.35, 0.35 / 0.16, {1, 0.8});
    Check(s.bothInClones && s.focusW == 2111 && s.outerW == 1206 && s.outerH == 808, "crop: top and bottom: both in clones");
    // 10% on every side: the crop has the box's shape, focus fits the game's targets.
    s = SizesFromOffer(2112, 1769, 0.2, 0.35, 0.35, 0.35 / 0.16, {0.8, 0.8});
    Check(!s.bothInClones && s.focusW == 2112 && s.focusH == 1769 && s.outerW == 965 && s.outerH == 809,
          "crop: a crop of the box's shape: focus at the game's size, outer in clones");
    s = SizesFromOffer(2111, 1768, 0.2, 0.35, 0.35, 0.35 / 0.16, {0.8, 0.8});
    Check(!s.bothInClones && s.focusW == 2111 && s.focusH == 1768, "crop: a pixel of rounding: focus clamped to the game's");
    // A box a little flatter than the crop (35% x 34.9%): 5 rows short, under 1% of focus: grown, not both in clones.
    s = SizesFromOffer(2112, 1769, 0.2, 0.35, 0.349, 0.35 / 0.16, {0.8, 0.8});
    Check(!s.bothInClones && std::strcmp(s.grown, "focus") == 0 && s.focusH == 1769,
          "crop: focus a few rows short of the game's size: grown, not both in clones");
    // Outer larger than focus (periphery 50%): the targets are the cropped outer, focus in clones.
    s = SizesFromOffer(2715, 2021, 0.5, 0.35, 0.35, 1.0, cropA);
    Check(s.outerW == 2715 && s.outerH == 2021 && s.focusW < 2715 && !s.bothInClones && s.nativeW == 6033,
          "crop: outer larger than focus: outer at the game's size, its targets smaller");

    // The view the game renders against the one located now.
    const float startView[2][4] = {{-1.2f, 0.9f, 1.0f, -1.1f}, {-0.9f, 1.2f, 1.0f, -1.1f}};
    float sameView[2][4], croppedView[2][4];
    std::memcpy(sameView, startView, sizeof(sameView));
    std::memcpy(croppedView, startView, sizeof(croppedView));
    sameView[1][3] += 0.001f;
    croppedView[0][2] -= 0.21f;
    Check(SameView(startView, sameView), "view: within the library's tangent check: the same");
    Check(!SameView(startView, croppedView), "view: a crop changed in the menu: another view");

    const uint32_t outer[2][2] = {{3018, 2528}, {3018, 2528}};
    const uint32_t focus[2][2] = {{2113, 1770}, {2113, 1770}};
    const float window[2][4] = {{0.25f, 0.3f, 0.5f, 0.4f}, {0.25f, 0.3f, 0.5f, 0.4f}};
    AtlasLayout a = LayoutAtlas(outer, focus, false, window);
    Check(a.width == 6036 && a.height == 2528 + 1770, "atlas: two outer views over two focus views");
    Check(a.view[1].x == 3018 && a.view[1].y == 0 && a.view[2].x == 0 && a.view[2].y == 2528 && a.view[3].x == 2113 &&
              a.view[3].y == 2528,
          "atlas: the views' places");
    Check(Near(a.uv[0][2], 0.5) && Near(a.uv[1][0], 0.5) && Near(a.uv[2][1], 2528.0 / 4298) &&
              Near(a.uv[3][2], 2113.0 / 6036) && Near(a.uv[3][3], 1770.0 / 4298),
          "atlas: uv in SDK order");
    // Focus larger than outer (clones on both): the focus row is the wider one.
    const uint32_t big[2][2] = {{3380, 2831}, {3380, 2831}};
    const uint32_t small[2][2] = {{1509, 1264}, {1509, 1264}};
    a = LayoutAtlas(small, big, false, window);
    Check(a.width == 6760 && a.height == 1264 + 2831, "atlas: a wider focus row sets the width");
    a = LayoutAtlas(outer, focus, true, window);
    Check(a.width == 6036 && a.height == 2528, "atlas outer alone: the outer row only");
    Check(Near(a.uv[2][0], 0.25 * 0.5) && Near(a.uv[2][1], 0.3) && Near(a.uv[2][2], 0.25) && Near(a.uv[2][3], 0.4) &&
              Near(a.uv[3][0], 0.5 + 0.25 * 0.5),
          "atlas outer alone: each focus view is its window in its outer view");

    // Box centres: tangents off the eye's axis to NDC of the eye's projection (left, right, up, down tangents).
    const float fov[4] = {-1.2f, 0.9f, 1.0f, -1.1f};
    float ndc[2];
    TangentToNdc(fov, -0.15f, -0.05f, ndc);
    Check(Near(ndc[0], 0) && Near(ndc[1], 0), "box centre: the projection's middle is NDC 0, 0");
    TangentToNdc(fov, 0.9f, 1.0f, ndc);
    Check(Near(ndc[0], 1) && Near(ndc[1], 1), "box centre: the right and upper edges are NDC 1, 1");
    TangentToNdc(fov, -1.2f, -1.1f, ndc);
    Check(Near(ndc[0], -1) && Near(ndc[1], -1), "box centre: the left and lower edges are NDC -1, -1");
    TangentToNdc(fov, 0, 0, ndc);
    Check(Near(ndc[0], 0.3f / 2.1f, 1e-6) && Near(ndc[1], 0.1f / 2.1f, 1e-6), "box centre: the eye's axis off-centre");
    // A box converged at 0.25 m with a 63 mm IPD: about 0.126 to the nose in each eye.
    const float sym[4] = {-1, 1, 1, -1};
    TangentToNdc(sym, 0.126f, 0, ndc);
    Check(Near(ndc[0], 0.126f, 1e-6) && Near(ndc[1], 0), "box centre: a symmetric FOV keeps the tangent");

    // Image check: the focus view whole, outer over the same window, both in atlas uv.
    a = LayoutAtlas(outer, focus, false, window);
    CheckWindow c = ImageCheckWindow(a.uv[1], a.uv[3], window[1]);
    Check(Near(c.focusOffset[0], a.uv[3][0]) && Near(c.focusOffset[1], a.uv[3][1]) &&
              Near(c.focusScale[0], a.uv[3][2]) && Near(c.focusScale[1], a.uv[3][3]),
          "image check: the right focus view whole");
    Check(Near(c.outerOffset[0], (3018 + 0.25 * 3018) / 6036.0) && Near(c.outerOffset[1], 0.3 * 2528 / 4298.0, 1e-6) &&
              Near(c.outerScale[0], 0.5 * 3018 / 6036.0) && Near(c.outerScale[1], 0.4 * 2528 / 4298.0, 1e-6),
          "image check: the right eye's window in its outer view");
    // A window at the outer view's corner, outer smaller than focus (outer in clones).
    const float corner[4] = {0.0f, 0.6f, 0.4f, 0.4f};
    a = LayoutAtlas(small, big, false, window);
    c = ImageCheckWindow(a.uv[0], a.uv[2], corner);
    Check(Near(c.outerOffset[0], 0) && Near(c.outerOffset[1], 0.6 * 1264 / 4095.0, 1e-6) &&
              Near(c.outerScale[0], 0.4 * 1509 / 6760.0, 1e-6) && Near(c.outerScale[1], 0.4 * 1264 / 4095.0, 1e-6) &&
              Near(c.focusOffset[1], 1264 / 4095.0, 1e-6) && Near(c.focusScale[0], 3380 / 6760.0, 1e-6),
          "image check: a corner window, outer smaller than focus");
    // The far corner of the window lands on the outer view's corner.
    Check(Near(c.outerOffset[1] + c.outerScale[1], a.uv[0][1] + a.uv[0][3], 1e-6),
          "image check: the window's lower edge on outer's lower edge");

    // The angle between the eyes' orientations (x, y, z, w).
    const double deg = 3.14159265358979 / 180;
    auto turnY = [](double rad, float q[4]) {
        q[0] = 0;
        q[1] = static_cast<float>(std::sin(rad / 2));
        q[2] = 0;
        q[3] = static_cast<float>(std::cos(rad / 2));
    };
    float l[4], rq[4];
    turnY(0, l);
    turnY(0, rq);
    Check(Near(EyesTurn(l, rq), 0) && EyesTurn(l, rq) < kEyesParallelRad, "eyes: the same orientation: parallel");
    turnY(0.3 * deg, rq);
    Check(Near(EyesTurn(l, rq), 0.3 * deg, 1e-5) && EyesTurn(l, rq) < kEyesParallelRad, "eyes: 0.3 degrees: parallel");
    turnY(5 * deg, rq);
    Check(Near(EyesTurn(l, rq), 5 * deg, 1e-5) && EyesTurn(l, rq) > kEyesParallelRad, "eyes: canted 5 degrees: turned");
    // The head turned and pitched: the same for both eyes, so they stay parallel; canted 5 degrees they stay turned.
    const float head[4] = {0.2f, 0.35f, -0.1f, 0.9095f};  // about unit
    auto mul = [](const float a4[4], const float b4[4], float out[4]) {
        out[0] = a4[3] * b4[0] + b4[3] * a4[0] + a4[1] * b4[2] - a4[2] * b4[1];
        out[1] = a4[3] * b4[1] + b4[3] * a4[1] + a4[2] * b4[0] - a4[0] * b4[2];
        out[2] = a4[3] * b4[2] + b4[3] * a4[2] + a4[0] * b4[1] - a4[1] * b4[0];
        out[3] = a4[3] * b4[3] - a4[0] * b4[0] - a4[1] * b4[1] - a4[2] * b4[2];
    };
    float hl[4], hr[4];
    turnY(0, l);
    turnY(0, rq);
    mul(head, l, hl);
    mul(head, rq, hr);
    Check(Near(EyesTurn(hl, hr), 0, 1e-5), "eyes: the head turned, eyes parallel: 0");
    turnY(-2.5 * deg, l);
    turnY(2.5 * deg, rq);
    mul(head, l, hl);
    mul(head, rq, hr);
    Check(Near(EyesTurn(hl, hr), 5 * deg, 1e-4), "eyes: the head turned, eyes canted 5 degrees: 5 degrees");
    const float zero[4] = {0, 0, 0, 0};
    Check(EyesTurn(zero, rq) < 0 && EyesTurn(rq, zero) < 0, "eyes: an untracked view's zeros: no answer");

    // Frame records: one a frame, taken in order; an untaken older one is dropped.
    RecordQueue<int> q;
    int r = 0;
    Check(!q.Take(r) && !q.Latest(r), "records: none at first");
    Check(q.Push(1, 10) == 0 && q.Take(r) && r == 10 && !q.Take(r), "records: frame 1's taken");
    Check(q.Push(2, 20) == 0 && q.Push(3, 30) == 1 && q.Count() == 1 && q.Take(r) && r == 30,
          "records: frame 2's not taken before frame 3's: dropped, frame 3's taken");
    Check(q.Latest(r) && r == 30, "records: the latest kept for the menu");
    Check(q.Push(4, 40) == 0 && q.Push(4, 41) == 0 && q.Count() == 2 && q.Take(r) && r == 40 && q.Take(r) && r == 41,
          "records: two of one frame both kept, in order");
    q.Push(5, 50);
    q.Clear();
    Check(!q.Take(r) && q.Latest(r) && r == 50, "records: cleared at the session's end, the latest still known");

    // Box jumps: a centre more than a quarter of the box (box 40% x 35% of the eye: 0.2 x 0.175 in NDC) off the last.
    const float still[2][2] = {{0, 0}, {0, 0}};
    const float small1[2][2] = {{0.19f, 0.17f}, {-0.19f, -0.17f}};
    const float rightX[2][2] = {{0, 0}, {0.21f, 0}};
    const float leftY[2][2] = {{0, -0.18f}, {0, 0}};
    Check(!BoxJump(still, still, 0.4, 0.35) && !BoxJump(still, small1, 0.4, 0.35), "box jumps: within a quarter: none");
    Check(BoxJump(still, rightX, 0.4, 0.35), "box jumps: the right eye's centre across");
    Check(BoxJump(still, leftY, 0.4, 0.35), "box jumps: the left eye's centre down");
    Check(!BoxJump(still, rightX, 0.5, 0.35), "box jumps: a wider box, the same move: none");

    // The vectors' answer to the core's frame generation: on at the first fresh frame, off after 3 s without one.
    VectorsGate gate;
    Check(!gate.On() && !gate.Note(false, 0) && !gate.On(), "vectors: none at first, frames without them keep it off");
    Check(gate.Note(true, 100) && gate.On(), "vectors: the first fresh frame turns it on");
    Check(!gate.Note(false, 100 + VectorsGate::kOffMs - 1) && gate.On(), "vectors: a gap under 3 s keeps it on");
    Check(!gate.Note(true, 3000) && !gate.Note(false, 3000 + VectorsGate::kOffMs - 1) && gate.On(),
          "vectors: a fresh frame starts the 3 s again");
    Check(gate.Note(false, 3000 + VectorsGate::kOffMs) && !gate.On(), "vectors: 3 s without them turn it off");
    Check(gate.Note(true, 9000) && gate.On(), "vectors: back on at the next fresh frame");
    return g_failures ? 1 : 0;
}

// A small JSON reader for settings.json: objects, arrays, strings (an escaped character kept as it is), numbers, true,
// false.
struct Json {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Json> items;
    std::vector<std::pair<std::string, Json>> members;
    const Json* get(const char* key) const {
        for (const auto& m : members)
            if (m.first == key)
                return &m.second;
        return nullptr;
    }
};
bool ParseJson(const char*& p, Json& out) {
    auto skip = [&p] {
        while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')
            ++p;
    };
    auto text = [&p](std::string& t) {
        if (*p != '"')
            return false;
        for (++p; *p && *p != '"'; ++p) {
            if (*p == '\\' && p[1])
                ++p;
            t += *p;
        }
        if (*p != '"')
            return false;
        ++p;
        return true;
    };
    skip();
    if (*p == '{') {
        out.type = Json::Object;
        ++p;
        skip();
        if (*p == '}')
            return ++p, true;
        for (;;) {
            std::pair<std::string, Json> m;
            skip();
            if (!text(m.first))
                return false;
            skip();
            if (*p++ != ':' || !ParseJson(p, m.second))
                return false;
            out.members.push_back(std::move(m));
            skip();
            if (*p == ',') {
                ++p;
                continue;
            }
            return *p++ == '}';
        }
    }
    if (*p == '[') {
        out.type = Json::Array;
        ++p;
        skip();
        if (*p == ']')
            return ++p, true;
        for (;;) {
            Json item;
            if (!ParseJson(p, item))
                return false;
            out.items.push_back(std::move(item));
            skip();
            if (*p == ',') {
                ++p;
                continue;
            }
            return *p++ == ']';
        }
    }
    if (*p == '"') {
        out.type = Json::String;
        return text(out.s);
    }
    if (!std::strncmp(p, "true", 4) || !std::strncmp(p, "false", 5)) {
        out.type = Json::Bool;
        out.b = *p == 't';
        p += out.b ? 4 : 5;
        return true;
    }
    char* end = nullptr;
    out.n = std::strtod(p, &end);
    if (end == p)
        return false;
    out.type = Json::Number;
    p = end;
    return true;
}

// The Upscaling card (settings.cpp) and settings.json.
int RunSettings() {
    std::printf("settings\n");
    const int failuresBefore = g_failures;
    using namespace sqvfr_mod;
    std::map<std::string, std::string> v;
    const auto get = [&v](const char* key, std::string& value) {
        const auto it = v.find(key);
        if (it == v.end())
            return false;
        value = it->second;
        return true;
    };
    Upscaling u = ReadUpscaling(get);
    Check(u == Upscaling{} && !u.on && u.upscaler == 0 && u.focusPercent == 100 && u.focusPreset == 0 &&
              u.peripheryPreset == 11 && u.fsrVersion == 0 && !u.dlss5,
          "card: nothing set: off; DLSS, focus DLAA, presets NVIDIA's and K, FSR 4, no DLSS5");
    v = {{"upscaling", "1"}, {"upscaler", "fsr"}, {"focus_mode", "50"}, {"focus_preset", "m"},
         {"periphery_preset", "f"}, {"fsr_version", "3"}, {"dlss5", "1"}};
    u = ReadUpscaling(get);
    Check(u.on && u.upscaler == 1 && u.focusPercent == 50 && u.focusPreset == 13 && u.peripheryPreset == 6 &&
              u.fsrVersion == 3 && u.dlss5,
          "card: every entry changed: on, FSR, Performance, M, F, FSR 3.1, DLSS5");
    bool modes = true;
    for (const char* m : {"100", "77", "67", "58", "50"}) {
        v = {{"focus_mode", m}};
        modes &= ReadUpscaling(get).focusPercent == std::atoi(m);
    }
    Check(modes, "card: focus modes 100, 77, 67, 58, 50 percent");
    v = {{"focus_preset", "k"}, {"periphery_preset", "k"}};
    u = ReadUpscaling(get);
    Check(u.focusPreset == 11 && u.peripheryPreset == 11, "card: preset K is NGX's 11");
    v = {{"upscaling", "yes"}, {"upscaler", "xess"}, {"focus_mode", "33"}, {"focus_preset", "K"},
         {"periphery_preset", ""}, {"fsr_version", "4"}, {"dlss5", "true"}};
    Check(ReadUpscaling(get) == Upscaling{}, "card: values not in settings.json read as the defaults");

    Upscaling on;
    on.on = true;
    Check(DescribeUpscaling(Upscaling{}) == "off", "card line: off");
    Check(DescribeUpscaling(on) == "on: NVIDIA DLSS, periphery DLAA preset K, focus DLAA (100%) preset default",
          "card line: on with the defaults");
    Upscaling fsr = on;
    fsr.upscaler = 1;
    fsr.fsrVersion = 3;
    fsr.focusPercent = 58;
    Check(DescribeUpscaling(fsr) == "on: AMD FSR (FSR 3.1), periphery DLAA, focus Balanced (58%)", "card line: FSR");
    Upscaling nr = on;
    nr.dlss5 = true;
    Check(DescribeUpscaling(nr) == "on: NVIDIA DLSS, periphery DLAA preset K, focus DLAA (100%) preset default, DLSS5 on",
          "card line: DLSS5");
    Check(UpscalingChanges(on, on).empty(), "card change: none");
    Upscaling live = on;
    live.focusPercent = 67;
    live.peripheryPreset = 6;
    Check(UpscalingChanges(on, live) == "focus mode Quality (67%), periphery preset F", "card change: live entries");
    Check(UpscalingChanges(Upscaling{}, on) == "upscaling on" &&
              UpscalingChanges(on, Upscaling{}) == "upscaling off (the game's TAA)",
          "card change: the switch, live");
    Check(UpscalingChanges(on, fsr) ==
              "upscaler AMD FSR, focus mode Balanced (58%), FSR version FSR 3.1 (applies at the game's next start)",
          "card change: the FSR version at the next start");

    // settings.json: its defaults are the mod's, every option maps to a setting of its own.
    std::ifstream file(QVFR_TEST_SETTINGS_JSON, std::ios::binary);
    std::stringstream text;
    text << file.rdbuf();
    const std::string json = text.str();
    const char* p = json.c_str();
    Json root;
    const bool parsed = !json.empty() && ParseJson(p, root);
    Check(parsed, "settings.json: read");
    const Json* entries = parsed ? root.get("settings") : nullptr;
    std::map<std::string, const Json*> byKey;
    if (entries)
        for (const Json& e : entries->items)
            if (const Json* key = e.get("key"))
                byKey[key->s] = &e;
    // The values: the Upscaling card's keys but dlss5 and the Rendering card's; the status lines apart.
    bool keys = byKey.size() == std::size(kUpscalingKeys) - 1 + kRenderingCardKeys + 2 && !byKey.count(kOffCardKey);
    for (size_t i = kRenderingCardKeys; i < std::size(kRenderingKeys); ++i)
        keys &= !byKey.count(kRenderingKeys[i]);
    for (const char* key : {kStateKey, kUpscalingStateKey}) {
        const auto it = byKey.find(key);
        const Json* type = it == byKey.end() ? nullptr : it->second->get("type");
        const Json* status = it == byKey.end() ? nullptr : it->second->get("status");
        keys &= type && type->s == "text" && status && status->b;
    }
    v.clear();
    for (const char* key : kUpscalingKeys) {
        if (std::strcmp(key, kOffCardKey) == 0)
            continue;
        const auto it = byKey.find(key);
        const Json* def = it == byKey.end() ? nullptr : it->second->get("default");
        keys &= def != nullptr;
        if (def)
            v[key] = def->type == Json::Bool ? (def->b ? "1" : "0") : def->s;
    }
    for (size_t i = 0; i < kRenderingCardKeys; ++i) {
        const auto it = byKey.find(kRenderingKeys[i]);
        const Json* def = it == byKey.end() ? nullptr : it->second->get("default");
        keys &= def != nullptr && def->type == Json::Bool;
        if (def)
            v[kRenderingKeys[i]] = def->b ? "1" : "0";
    }
    Check(keys, "settings.json: the cards' keys (not dlss5 and the keys off the cards), each with a default, and the "
                "two status lines");
    Check(ReadUpscaling(get) == Upscaling{} && ReadRendering(get) == Rendering{},
          "settings.json: its defaults are the mod's");
    bool options = true;
    for (const auto& [key, e] : byKey) {
        const Json* list = e->get("options");
        if (!list)
            continue;
        std::vector<Upscaling> seen;
        for (const Json& o : list->items) {
            v = {{key, o.get("value") ? o.get("value")->s : ""}};
            const Upscaling w = ReadUpscaling(get);
            for (const Upscaling& x : seen)
                options &= !(x == w);
            seen.push_back(w);
        }
    }
    Check(options, "settings.json: each option of a choice gives the mod a setting of its own");

    // The Rendering card and the keys off the cards.
    v.clear();
    Rendering r = ReadRendering(get);
    Check(r == Rendering{} && r.mvr && !r.mvrInstancing && r.focusCull && r.sunEffects && r.bonnetFromOuter &&
              r.bonnetOneImage && r.liveTrackFix && r.taaViews && r.taaMotionFix && !r.gpuSpans &&
              r.fourViews == 0 && RenderingChanged(r).empty(),
          "rendering: nothing set: MVR and every effect on, gpu_spans and the four views off, nothing named");
    v = {{"mvr", "0"},          {"mvr_instancing", "1"}, {"focus_cull", "0"},     {"sun_effects", "0"},
         {"bonnet_from_outer", "0"}, {"bonnet_one_image", "0"}, {"live_track_fix", "0"}, {"taa_views", "0"},
         {"taa_motion_fix", "0"}, {"gpu_spans", "1"}, {"mvr_four_views", "3"}};
    r = ReadRendering(get);
    Check(!r.mvr && r.mvrInstancing && !r.focusCull && !r.sunEffects && !r.bonnetFromOuter && !r.bonnetOneImage &&
              !r.liveTrackFix && !r.taaViews && !r.taaMotionFix && r.gpuSpans && r.fourViews == 3,
          "rendering: every key changed");
    Check(RenderingChanged(r) == "mvr=0, mvr_instancing=1, focus_cull=0, sun_effects=0, bonnet_from_outer=0, "
                                 "bonnet_one_image=0, live_track_fix=0, taa_views=0, taa_motion_fix=0, gpu_spans=1, mvr_four_views=3",
          "rendering: the changed keys named in qvfr.ini's names");
    v = {{"mvr", "off"}, {"focus_cull", "false"}, {"sun_effects", ""}, {"mvr_four_views", "5"}};
    Check(ReadRendering(get) == Rendering{}, "rendering: values other than 1 and 0 read as the defaults");
    v = {{"sun_effects", "0"}};
    Check(RenderingChanged(ReadRendering(get)) == "sun_effects=0", "rendering: one key changed");
    return g_failures != failuresBefore ? 1 : 0;
}

// The GPU times' text in the log (gpu_times.cpp).
int RunGpuTimes() {
    std::printf("GPU times\n");
    const int failuresBefore = g_failures;
    namespace gpu = qvfr::gpu;
    const auto name = [](int s) -> const char* {
        return s == gpu::P1OuterL ? "p1 outer L" : s == gpu::DlssOuterL ? "dlss outer L" : "dlss focus R";
    };
    const auto frame = [](float ms) {
        gpu::Result r;
        r.frameMs = ms;
        for (float& v : r.phaseMs) v = -1;
        for (float& v : r.spanMs) v = -1;
        return r;
    };
    sqvfr_mod::GpuTimes t;
    Check(t.Summary() == "GPU not measured" && t.Spans(name).empty(), "nothing measured");
    t.Add(frame(8));
    Check(t.Summary() == "GPU per frame 8.00 ms (each view: gpu_spans=1)" && t.Spans(name).empty(),
          "light, no upscaling: the frame alone");
    gpu::Result r = frame(10);
    r.spanMs[gpu::DlssOuterL] = 1;
    r.spanMs[gpu::DlssFocusR] = 2;
    t.Add(r);
    Check(t.Summary() == "GPU per frame 9.00 ms, upscaling 1.50 ms (each view: gpu_spans=1)",
          "light, upscaling in one frame of two: its part of the average frame");
    t.Reset();
    Check(t.Summary() == "GPU not measured", "a new interval starts empty");
    r.phaseMs[gpu::OuterL] = 4;
    r.phaseMs[gpu::OuterR] = 2;
    r.phaseMs[gpu::FocusL] = 1;
    r.phaseMs[gpu::FocusR] = 0.5f;
    r.spanMs[gpu::P1OuterL] = 0.25f;
    t.Add(r);
    t.Add(r);
    Check(t.Summary() == "GPU per frame 10.00 ms (outer L 4.00, outer R 2.00, focus L 1.00, focus R 0.50), upscaling "
                         "3.00 ms",
          "full: the views too");
    r.spanMs[gpu::P1OuterL] = -1;
    t.Add(r);
    Check(t.Spans(name) == "p1 outer L 0.250 (2 frames), dlss outer L 1.000, dlss focus R 2.000",
          "full: every span that ran, the number of frames where it did not run in all of them");
    return g_failures != failuresBefore ? 1 : 0;
}

// The status lines (status.cpp): the launcher shows 160 characters of a line.
int RunStatus() {
    std::printf("status\n");
    const int failuresBefore = g_failures;
    using namespace sqvfr_mod;
    const std::string clock = "19:21";
    const std::string lines[] = {StateStarting(clock),        StateOn(clock, 1207, 809, 2112, 1769, MultiViewName(1)),
                                 StateOlderProxy(),           StateWithoutQvfr(clock),
                                 StateNewGameBuild(clock),    StateUnusableLayout(clock),
                                 StateStopped(clock)};
    bool fit = true;
    for (const std::string& l : lines)
        fit &= !l.empty() && l.size() <= kStatusMax;
    Check(fit, "state lines: each fits the launcher's 160 characters");
    Check(StateOn(clock, 1207, 809, 2112, 1769, MultiViewName(1)) ==
              "On since 19:21: outer 1207 x 809, focus 2112 x 1769, MVR (NVIDIA)",
          "state: on, the sizes and MVR");
    Check(Contains(StateOlderProxy(), "older AMS2 QVFR standalone release") && Contains(StateOlderProxy(), "Update") &&
              Contains(StateOlderProxy(), "uninstall"),
          "state: the older proxy, update or uninstall it");
    Check(std::strcmp(MultiViewName(0), "MVR off") == 0 && std::strcmp(MultiViewName(2), "MVR (instancing)") == 0 &&
              std::strcmp(MultiViewName(3), "MVR stopped (see the log)") == 0,
          "state: MVR's names");
    Upscaling u;
    Check(UpscalingStatus(u, false, false) == "Off: the game's own TAA or MSAA" &&
              UpscalingStatus(u, true, true) == "Off: the game's own TAA or MSAA",
          "upscaling line: off, whatever the library found");
    u.on = true;
    Check(UpscalingStatus(u, false, false) == "On: NVIDIA DLSS, periphery DLAA preset K, focus DLAA (100%) preset default",
          "upscaling line: on");
    Check(Contains(UpscalingStatus(u, true, false), "without TAA: turn TAA on and MSAA off"),
          "upscaling line: the game's TAA missing");
    u.dlss5 = true;
    Check(Contains(UpscalingStatus(u, false, true), "; DLSS5 needs nvngx_dlssnr.dll") &&
              UpscalingStatus(u, false, true).size() <= kStatusMax,
          "upscaling line: DLSS5's model missing");
    Upscaling withFsr = u;
    withFsr.upscaler = 1;
    Check(UpscalingStatus(withFsr, false, false, true).rfind("Off: AMD FSR needs amd_fidelityfx_*_dx12.dll", 0) == 0 &&
              Contains(UpscalingStatus(withFsr, false, false, true), "Update Sim-QVFR") &&
              UpscalingStatus(withFsr, false, false, false).rfind("On: AMD FSR", 0) == 0,
          "upscaling line: FSR without AMD's DLLs beside the mod or in Sim-QVFR's folder");
    Check(UpscalingStatus(u, false, false, true).rfind("On: NVIDIA DLSS", 0) == 0 &&
              UpscalingStatus(Upscaling{}, false, false, true) == "Off: the game's own TAA or MSAA",
          "upscaling line: AMD's DLLs missing matter only for FSR");
    bool fitUp = true;
    for (int up : {0, 1})
        for (bool taa : {false, true})
            for (bool nr : {false, true})
                for (bool noFsr : {false, true}) {
                    Upscaling w;
                    w.on = w.dlss5 = true;
                    w.upscaler = up;
                    w.focusPercent = 77;
                    w.focusPreset = 13;
                    w.peripheryPreset = 6;
                    w.fsrVersion = 3;
                    fitUp &= UpscalingStatus(w, taa, nr, noFsr).size() <= kStatusMax;
                }
    Check(fitUp, "upscaling line: the longest fit");

    Check(MultiViewAnswer(false, 1, false) == SQVFR_MULTI_VIEW_NONE, "badge: not started: none");
    Check(MultiViewAnswer(true, 0, false) == SQVFR_MULTI_VIEW_NONE && MultiViewAnswer(true, 0, true) == SQVFR_MULTI_VIEW_NONE,
          "badge: MVR off: none, also with outer alone");
    Check(MultiViewAnswer(true, 1, false) == SQVFR_MULTI_VIEW_NVIDIA &&
              MultiViewAnswer(true, 2, false) == SQVFR_MULTI_VIEW_SOFTWARE &&
              MultiViewAnswer(true, 3, false) == SQVFR_MULTI_VIEW_FALLBACK,
          "badge: NVIDIA's MVR, instancing, stopped");
    Check(MultiViewAnswer(true, 1, true) == SQVFR_MULTI_VIEW_EYES_ONLY, "badge: outer alone: the eyes only");

    std::vector<std::wstring> names;
    for (int i = 0; i < 33; ++i) {
        wchar_t n[64];
        std::swprintf(n, std::size(n), L"qvfr_202612%02d_120000_AMS2AVX.log", i);
        names.push_back(n);
    }
    const std::vector<std::wstring> others = {L"notes.txt", L"qvfr.log", L"qvfr_mine.log", L"qvfr_1_before_the_update.log",
                                              L"qvfr_20261101_120000_AMS2AVX.txt"};
    names.insert(names.end(), others.begin(), others.end());
    const std::vector<std::wstring> old = qvfr::OldLogs(names, 30);
    Check(old.size() == 4 && old.front() == L"qvfr_20261200_120000_AMS2AVX.log" &&
              old.back() == L"qvfr_20261203_120000_AMS2AVX.log",
          "logs: 33 kept to 29 before this start's, the oldest first, other files left");

    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path() / L"qvfr_old_logs_test";
    fs::remove_all(dir, ec);
    qvfr::RemoveOldLogs(dir);
    Check(!fs::exists(dir), "logs: no folder yet: nothing done");
    fs::create_directories(dir, ec);
    for (const std::wstring& n : names) std::ofstream(dir / n) << "x";
    qvfr::RemoveOldLogs(dir);
    size_t left = 0;
    for (const std::wstring& n : names) left += fs::exists(dir / n);
    bool othersLeft = true;
    for (const std::wstring& n : others) othersLeft = othersLeft && fs::exists(dir / n);
    Check(left == 29 + others.size() && othersLeft && !fs::exists(dir / old.back()) && fs::exists(dir / names[4]),
          "logs: the folder keeps the newest 29 and every other file");
    fs::remove_all(dir, ec);

    names.resize(29);
    Check(qvfr::OldLogs(names, 30).empty(), "logs: 29 and this start's: none removed");
    return g_failures != failuresBefore ? 1 : 0;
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
    int failed = RunMaths() ? 1 : 0;
    std::printf("maths: %s\n", failed ? "FAIL" : "PASS");
    const int settingsFailed = RunSettings();
    std::printf("settings: %s\n", settingsFailed ? "FAIL" : "PASS");
    failed += settingsFailed;
    const int gpuTimesFailed = RunGpuTimes();
    std::printf("GPU times: %s\n", gpuTimesFailed ? "FAIL" : "PASS");
    failed += gpuTimesFailed;
    const int statusFailed = RunStatus();
    std::printf("status: %s\n", statusFailed ? "FAIL" : "PASS");
    failed += statusFailed;
    for (const wchar_t* name : {L"alone", L"proxy", L"proxy-passthrough", L"old-proxy", L"opencomposite"}) {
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
