#include "runtime.h"

#include "common.h"
#include "diag.h"
#include "framegen.h"
#include "vectorxr_alert.h"
#include "vectorxr_switch.h"
#include "xr_layer.h"
#include "xr_layer_order.h"

#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>

namespace qvfr::runtime {

namespace {

bool g_openxr = false;
bool g_passthrough = false;
std::wstring g_backend;
HMODULE g_self = nullptr;

std::wstring GetEnv(const wchar_t* name) {
    wchar_t buf[4096];
    DWORD n = GetEnvironmentVariableW(name, buf, 4096);
    return n > 0 && n < 4096 ? std::wstring(buf, n) : std::wstring();
}

// Puts our value first and keeps what the player already had (';' separates paths and layer names on Windows).
void PrependEnv(const wchar_t* name, const std::wstring& value) {
    const std::wstring old = GetEnv(name);
    const std::wstring v = old.empty() ? value : value + L";" + old;
    SetEnvironmentVariableW(name, v.c_str());
    Log("Runtime: %s=%s%s", Narrow(name).c_str(), Narrow(v).c_str(), old.empty() ? "" : " (the previous value kept after ours)");
}

bool Elevated() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION e{};
    DWORD n = 0;
    BOOL ok = GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &n);
    CloseHandle(tok);
    return ok && e.TokenIsElevated;
}

std::wstring Lower(std::wstring s) {
    for (auto& ch : s) ch = (wchar_t)towlower(ch);
    return s;
}

DWORD RegDword(HKEY key, const wchar_t* name, DWORD def) {
    DWORD v = 0, len = sizeof(v);
    return RegGetValueW(key, nullptr, name, RRF_RT_REG_DWORD, nullptr, &v, &len) == ERROR_SUCCESS ? v : def;
}

std::string g_layersOn, g_layersOff;  // "folder\file.json" of the enabled and disabled implicit layers

// OpenXR Toolkit keeps its settings per application in HKCU\SOFTWARE\OpenXR_Toolkit\<application name>; under
// OpenComposite the name is "OpenComposite_<exe name>". The mod never changes them (decision M8.4).
void CheckToolkit() {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const std::wstring app = L"OpenComposite_" + fs::path(exe).stem().wstring();
    HKEY key = nullptr;
    DWORD bypass = 0, eye = 0, vrs = 0, scaling = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, (L"SOFTWARE\\OpenXR_Toolkit\\" + app).c_str(), 0, KEY_READ, &key) == ERROR_SUCCESS) {
        bypass = RegDword(key, L"bypass", 0);
        eye = RegDword(key, L"eye_tracking", 0);
        vrs = RegDword(key, L"vrs", 0);
        scaling = RegDword(key, L"scaling_type", 0);
        RegCloseKey(key);
    }
    char buf[256];
    if (bypass) {
        snprintf(buf, sizeof(buf), "installed, off for %s (bypass=1)", Narrow(app).c_str());
        diag::Set("OpenXR Toolkit", buf);
        return;
    }
    snprintf(buf, sizeof(buf), "ON for %s (eye_tracking=%lu, vrs=%lu, scaling_type=%lu)", Narrow(app).c_str(), eye, vrs,
             scaling);
    diag::Set("OpenXR Toolkit", buf);
    if (eye) {
        diag::Report(diag::Level::Warning, "toolkit",
                     "OpenXR Toolkit is on for AMS2 with its Eye tracking on. The Toolkit then attaches its own eye "
                     "tracking actions, and OpenComposite stops the game at start with the error "
                     "XR_ERROR_ACTIONSETS_ALREADY_ATTACHED. Turn off Eye tracking in the Toolkit for AMS2, or turn the "
                     "Toolkit off for AMS2.");
        return;
    }
    std::string extra;
    if (vrs) extra += " Its Foveated rendering is on (vrs=" + std::to_string(vrs) + ").";
    if (scaling) extra += " Its upscaling is on (scaling_type=" + std::to_string(scaling) + ").";
    diag::Report(diag::Level::Warning, "toolkit",
                 "OpenXR Toolkit is on for AMS2. Keep its Eye tracking, Foveated rendering and upscaling off for AMS2 "
                 "(the mod does the foveated rendering).%s If the game stops at start with the OpenComposite error "
                 "XR_ERROR_ACTIONSETS_ALREADY_ATTACHED (some Toolkit builds attach eye tracking actions anyway), turn the "
                 "Toolkit off for AMS2.",
                 extra.c_str());
}

// VectorXR's layer is on in the registry; VectorXR has a switch of its own.
void CheckVectorXr() {
    const std::filesystem::path settings = vectorxr::SettingsFile();
    const vectorxr::Switch state = vectorxr::ReadSwitch(settings);
    if (state == vectorxr::Switch::Off) {
        diag::Set("VectorXR", "off in its app; its OpenXR layer still loads and only passes the calls on");
        Log("Runtime: VectorXR's OpenXR layer loads into the game, but VectorXR is off in its app: no warning");
        return;
    }
    if (state == vectorxr::Switch::Unknown)
        Log("Runtime: VectorXR's settings could not be read (%s): it counts as on", Narrow(settings.wstring()).c_str());
    diag::Set("VectorXR", "on");
    diag::Report(diag::Level::Warning, "vectorxr",
                 "VectorXR is on. On some PCs the picture in the headset stutters with it. If it does on yours, disable "
                 "VectorXR and restart the game.");
    static bool shown = false;  // the layer can be in both registry roots
    if (!shown && !g_passthrough && Cfg().vectorXrAlert && Cfg().warningBox) vectorxr::ShowAlert(g_self);
    shown = true;
}

void LogImplicitLayers(HKEY root, const char* rootName) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", 0, KEY_READ, &key) != ERROR_SUCCESS) {
        Log("Runtime: OpenXR implicit layers in %s: none", rootName);
        return;
    }
    for (DWORD i = 0;; ++i) {
        wchar_t name[1024];
        DWORD nameLen = 1024, type = 0, data = 0, dataLen = sizeof(data);
        LONG r = RegEnumValueW(key, i, name, &nameLen, nullptr, &type, (BYTE*)&data, &dataLen);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r != ERROR_SUCCESS) continue;
        const bool on = type == REG_DWORD && data == 0;
        Log("Runtime: OpenXR implicit layer (%s) %s: %s", rootName, Narrow(name).c_str(),
            type != REG_DWORD ? "unknown value type" : on ? "enabled" : "disabled");
        const fs::path manifest = name;
        const std::string shortName =
            Narrow((manifest.parent_path().filename() / manifest.filename()).wstring());
        std::string& list = on ? g_layersOn : g_layersOff;
        list += (list.empty() ? "" : ", ") + shortName;
        if (!on) continue;
        const std::wstring lower = Lower(name);
        if (lower.find(L"xr_apilayer_dienertech_vectorxr") != std::wstring::npos) CheckVectorXr();
        if (lower.find(L"xr_apilayer_mbucchia_toolkit") != std::wstring::npos) CheckToolkit();
        if (lower.find(L"quad-views-foveated") != std::wstring::npos)
            diag::Report(diag::Level::Info, "mbucchia-quad-views",
                         "The Quad-Views-Foveated OpenXR layer (mbucchia) is enabled. It has no effect on AMS2: the mod "
                         "never asks the runtime for quad views. Quad views for AMS2 are set in %s.",
                         Narrow(IniFile().wstring()).c_str());
    }
    RegCloseKey(key);
}

// The enabled implicit layers under one registry root, in the order the loader reads them.
void AddImplicitManifests(HKEY root, std::vector<std::wstring>& out) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", 0, KEY_READ, &key) != ERROR_SUCCESS)
        return;
    for (DWORD i = 0;; ++i) {
        wchar_t name[1024];
        DWORD nameLen = 1024, type = 0, data = 0, dataLen = sizeof(data);
        LONG r = RegEnumValueW(key, i, name, &nameLen, nullptr, &type, (BYTE*)&data, &dataLen);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r == ERROR_SUCCESS && type == REG_DWORD && data == 0) out.push_back(name);
    }
    RegCloseKey(key);
}

bool g_movedLayerHasGaze = false;
std::string g_movedLayers;  // names of the layers moved below ours, for the report when VR does not start

// The loader reports why it refuses layers only through OutputDebugString (and stderr, which a game does not have).
// Without a debugger OutputDebugString raises DBG_PRINTEXCEPTION_WIDE_C and then DBG_PRINTEXCEPTION_C, which a vectored
// handler sees before the system swallows them; the handler only copies the text and lets the exception go on.
PVOID g_debugHandler = nullptr;
std::mutex g_debugM;
std::string g_lastDebug;
int g_debugLines = 0;

void LogDebugText(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    std::lock_guard lock(g_debugM);
    if (s.empty() || s == g_lastDebug || g_debugLines >= 300) return;
    g_lastDebug = s;
    ++g_debugLines;
    Log("Debug output (OpenXR loader, OpenComposite or a layer): %s", s.c_str());
}

LONG CALLBACK DebugStringHandler(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD* r = e->ExceptionRecord;
    constexpr DWORD kWide = 0x4001000A;  // DBG_PRINTEXCEPTION_WIDE_C
    if (r->ExceptionCode == kWide && r->NumberParameters >= 2 && r->ExceptionInformation[1])
        LogDebugText(Narrow(std::wstring(reinterpret_cast<const wchar_t*>(r->ExceptionInformation[1]),
                                         wcsnlen(reinterpret_cast<const wchar_t*>(r->ExceptionInformation[1]), 4096))));
    else if (r->ExceptionCode == DBG_PRINTEXCEPTION_C && r->NumberParameters >= 2 && r->ExceptionInformation[1])
        LogDebugText(std::string(reinterpret_cast<const char*>(r->ExceptionInformation[1]),
                                 strnlen(reinterpret_cast<const char*>(r->ExceptionInformation[1]), 4096)));
    return EXCEPTION_CONTINUE_SEARCH;
}

void LogManifest(const std::wstring& file) {
    std::ifstream f{fs::path(file), std::ios::binary};
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::string flat;
    for (char ch : text.substr(0, 1500)) {
        if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
        if (ch == ' ' && !flat.empty() && flat.back() == ' ') continue;
        flat += ch;
    }
    Log("Runtime: manifest %s: %s", Narrow(file).c_str(), flat.c_str());
}

// Implicit layers that provide the gaze sit above our layer, so our gaze calls would miss them (xr_layer_order.h). For
// this process only they are turned off as implicit layers and enabled again after ours. Nothing outside the process
// changes: other OpenXR applications keep their layers as they are.
void AddGazeLayers(std::wstring& layerPath, std::wstring& enable) {
    // OpenComposite's loader reads only two names from XR_ENABLE_API_LAYERS right (xr_layer_order.h): ours and one more.
    const std::wstring playerLayers = GetEnv(L"XR_ENABLE_API_LAYERS");
    if (!playerLayers.empty()) {
        Log("Runtime: OpenXR gaze layers: none moved, XR_ENABLE_API_LAYERS already names %s and OpenComposite's loader "
            "reads only two names",
            Narrow(playerLayers).c_str());
        return;
    }
    xrorder::Input in;
    in.maxMoved = 1;
    AddImplicitManifests(HKEY_LOCAL_MACHINE, in.enabledManifests);
    AddImplicitManifests(HKEY_CURRENT_USER, in.enabledManifests);
    in.setting = Cfg().openxrGazeLayers;
    in.layerPath = GetEnv(L"XR_API_LAYER_PATH");
    in.ownLayer = xrlayer::kLayerName;
    in.envSet = [](const std::string& name) {
        wchar_t buf[2];
        return GetEnvironmentVariableW(Widen(name).c_str(), buf, 2) != 0;
    };
    const xrorder::Plan plan = xrorder::MakePlan(in);
    for (const std::string& note : plan.notes) Log("Runtime: OpenXR gaze layers: %s", note.c_str());
    std::string moved;
    for (const xrorder::Layer& l : plan.move) {
        SetEnvironmentVariableW(Widen(l.disableEnv).c_str(), L"1");
        if (!l.folder.empty()) layerPath += L";" + l.folder;
        enable += L";" + Widen(l.name);
        g_movedLayerHasGaze |= l.declaresGaze;
        moved += (moved.empty() ? "" : ", ") + l.name;
        Log("Runtime: OpenXR layer %s moved below the mod's layer for this process (%s; %s=1, manifest %s)", l.name.c_str(),
            l.reason.c_str(), l.disableEnv.c_str(), Narrow(l.manifest).c_str());
        LogManifest(l.manifest);
    }
    g_movedLayers = moved;
    if (!moved.empty()) diag::Set("OpenXR gaze layers", "moved below the mod's layer in this game: " + moved);
}

void LogActiveRuntime() {
    wchar_t buf[1024] = {};
    DWORD len = sizeof(buf);
    LONG r = RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", L"ActiveRuntime", RRF_RT_REG_SZ, nullptr, buf,
                          &len);
    const std::wstring env = GetEnv(L"XR_RUNTIME_JSON");
    const std::string active = r == ERROR_SUCCESS ? Narrow(buf) : "(none)";
    Log("Runtime: OpenXR active runtime in the system: %s%s%s", active.c_str(),
        env.empty() ? "" : "; XR_RUNTIME_JSON set outside the mod: ", Narrow(env).c_str());
    diag::Set("OpenXR active runtime", env.empty() ? active : Narrow(env) + " (XR_RUNTIME_JSON, set outside the mod)");
    const std::wstring used = Lower(env.empty() ? std::wstring(r == ERROR_SUCCESS ? buf : L"") : env);
    if (used.find(L"pimax") != std::wstring::npos)
        diag::Report(diag::Level::Info, "pimax-quad-views",
                     "The active OpenXR runtime is Pimax's. Its quad views (Pimax OpenXR Quadviews in Pimax Play) have no "
                     "effect on AMS2: the mod never asks the runtime for quad views. Quad views for AMS2 are set in %s.",
                     Narrow(IniFile().wstring()).c_str());
}

}  // namespace

// The release layout (docs/architecture.md): x64\openvr_api.dll = the proxy, x64\qvfr\openvr\ = the Valve DLL,
// x64\qvfr\opencomposite\ = OpenComposite, x64\qvfr\XR_APILAYER_AMS2QVFR_eye_gaze.json = the layer manifest (shipped,
// library_path "..\openvr_api.dll" relative to it). The mod never chooses the OpenXR runtime.
std::wstring Prepare(HMODULE self) {
    g_self = self;
    wchar_t selfPath[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(self, selfPath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    const fs::path dir = fs::path(selfPath).parent_path();
    const fs::path qvfr = dir / L"qvfr";
    const Config& c = Cfg();
    fs::path oc = c.openComposite.empty() ? qvfr / L"opencomposite" / L"openvr_api.dll" : fs::path(c.openComposite);
    if (oc.is_relative()) oc = dir / oc;
    oc = oc.lexically_normal();
    if (g_passthrough) {
        std::error_code ec;
        if (!fs::exists(oc, ec)) {
            g_backend = (qvfr / L"openvr" / L"openvr_api.dll").wstring();
            Log("Pass-through: ERROR: OpenComposite %s is missing, so the game starts in SteamVR without Sim-QVFR "
                "(reinstall the standalone release, or start the game from Steam)",
                Narrow(oc.wstring()).c_str());
            return g_backend;
        }
        g_openxr = true;  // the OpenXR loader's debug output goes to the log during VR_Init
        g_backend = oc.wstring();
        Log("Pass-through: the game was started by Sim-QVFR's launcher, so the AMS2 QVFR Sim-QVFR mod renders this "
            "launch: the proxy loads OpenComposite %s whatever [runtime] path says, installs nothing and hands the game "
            "OpenComposite's own interfaces; qvfr.ini's settings don't apply to this launch",
            Narrow(g_backend).c_str());
        return g_backend;
    }
    g_openxr = c.pathOpenXr;
    if (!g_openxr) {
        g_backend = (qvfr / L"openvr" / L"openvr_api.dll").wstring();
        return g_backend;
    }
    g_backend = oc.wstring();
    Log("Runtime: path=openxr, backend OpenComposite %s", Narrow(g_backend).c_str());
    if (!c.openxrLayer) {
        Log("Runtime: openxr_layer=0: no gaze on the OpenXR path (FFR only)");
        diag::Set("OpenXR mod layer", "off (openxr_layer=0): no eye tracking on path=openxr");
        return g_backend;
    }
    const fs::path manifest = qvfr / (Widen(xrlayer::kLayerName) + L".json");
    std::error_code ec;
    if (!fs::exists(manifest, ec)) {
        Log("Runtime: ERROR: the OpenXR layer manifest %s is missing (reinstall the mod); no gaze on the OpenXR path",
            Narrow(manifest.wstring()).c_str());
        diag::Report(diag::Level::Serious, "layer-manifest",
                     "The mod's file %s is missing, so there is no eye tracking on path=openxr (the focus area stays "
                     "straight ahead). Reinstall the mod.",
                     Narrow(manifest.wstring()).c_str());
        return g_backend;
    }
    std::wstring layerPath = qvfr.wstring(), enable = Widen(xrlayer::kLayerName);
    const bool elevated = Elevated();
    // Elevated, the loader ignores XR_API_LAYER_PATH: a moved layer would be lost, so everything stays where it is.
    if (!elevated) Guarded("runtime gaze layers", [&] { AddGazeLayers(layerPath, enable); });
    if (elevated)
        diag::Report(diag::Level::Warning, "elevated",
                     "The game runs as administrator. The OpenXR loader then ignores the mod's environment, so the mod's "
                     "OpenXR layer does not load and there is no eye tracking on path=openxr. Start the game normally.");
    PrependEnv(L"XR_API_LAYER_PATH", layerPath);
    PrependEnv(L"XR_ENABLE_API_LAYERS", enable);
    diag::Set("OpenXR mod layer", "set up for the OpenXR loader, not loaded yet");
    return g_backend;
}

void LogStartup() {
    diag::Set("Path", g_passthrough ? "pass-through (started by Sim-QVFR's launcher: its mod renders this launch)"
                      : g_openxr    ? "openxr (OpenComposite to the system's OpenXR runtime)"
                                    : "openvr (the Valve openvr_api.dll to SteamVR)");
    if (!g_openxr) return;
    LogActiveRuntime();
    LogImplicitLayers(HKEY_LOCAL_MACHINE, "HKLM");
    LogImplicitLayers(HKEY_CURRENT_USER, "HKCU");
    diag::Set("OpenXR layers", "enabled: " + (g_layersOn.empty() ? std::string("none") : g_layersOn) +
                                   "; disabled: " + (g_layersOff.empty() ? std::string("none") : g_layersOff));
    if (!g_passthrough)
        Log("Runtime: the loader puts implicit layers closest to the game and XR_ENABLE_API_LAYERS layers (ours) after "
            "them, closest to the runtime");
}

void DecidePassthrough() { g_passthrough = framegen::SimQvfrStarted(); }
bool Passthrough() { return g_passthrough; }
bool OpenXrPath() { return g_openxr; }
bool MovedLayerHasGaze() { return g_movedLayerHasGaze; }

void BeginBackendInit() {
    if (!g_openxr || g_debugHandler) return;
    g_debugHandler = AddVectoredExceptionHandler(1, DebugStringHandler);
}

void EndBackendInit(bool started) {
    if (g_debugHandler) {
        RemoveVectoredExceptionHandler(g_debugHandler);
        g_debugHandler = nullptr;
    }
    if (!started && !g_movedLayers.empty())
        diag::Report(diag::Level::Serious, "gaze-layers-vr",
                     "VR did not start after the mod loaded the OpenXR layers %s below its own layer. Set "
                     "openxr_gaze_layers=off in [runtime] of %s to start VR without them, and send the log from "
                     "x64\\qvfr\\logs\\ to the mod's author.",
                     g_movedLayers.c_str(), Narrow(IniFile().wstring()).c_str());
}

}  // namespace qvfr::runtime
