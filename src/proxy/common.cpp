#include "common.h"

#include "presets.h"
#include "fps_hud.h"
#include "live_cfg.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <thread>

namespace qvfr {

std::atomic<bool> g_diagDisabled{false};

namespace {

std::mutex g_logMutex;
FILE* g_log = nullptr;
bool g_logTried = false;
fs::path g_logFile;
Config g_cfg;
fs::path g_base;

const auto g_t0 = std::chrono::steady_clock::now();

void OpenLogLocked() {
    if (g_logTried) return;
    g_logTried = true;
    std::error_code ec;
    fs::create_directories(LogDir(), ec);
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring name = L"qvfr_" + Widen(LocalTimeStamp()) + L"_" + fs::path(exe).stem().wstring() + L".log";
    g_logFile = LogDir() / name;
    g_log = _wfopen(g_logFile.c_str(), L"wb");
}

const char kDefaultIni[] =
#include "default_ini.inc"
    ;

std::string IniString(const fs::path& ini, const wchar_t* sec, const wchar_t* key, const wchar_t* def) {
    wchar_t buf[64];
    GetPrivateProfileStringW(sec, key, def, buf, 64, ini.c_str());
    return Narrow(buf);
}

int IniInt(const fs::path& ini, const wchar_t* sec, const wchar_t* key, int def) {
    wchar_t buf[64];
    GetPrivateProfileStringW(sec, key, L"", buf, 64, ini.c_str());
    if (!buf[0]) return def;
    return (int)wcstol(buf, nullptr, 0);  // 0x.. or decimal
}

float IniFloat(const fs::path& ini, const wchar_t* sec, const wchar_t* key, float def) {
    wchar_t buf[64];
    GetPrivateProfileStringW(sec, key, L"", buf, 64, ini.c_str());
    return buf[0] ? (float)_wtof(buf) : def;
}

std::wstring IniPathValue(const fs::path& ini, const wchar_t* sec, const wchar_t* key) {
    wchar_t buf[4096];  // also [benchmark] sequence, which can be long
    GetPrivateProfileStringW(sec, key, L"", buf, 4096, ini.c_str());
    return buf;
}

bool IniHas(const fs::path& ini, const wchar_t* sec, const wchar_t* key) {
    wchar_t buf[8];
    GetPrivateProfileStringW(sec, key, L"", buf, 8, ini.c_str());
    return buf[0] != 0;
}

// Clamps like the mbucchia layer does, and logs a changed value.
float Ranged(const char* key, float v, float lo, float hi) {
    const float r = !(v >= lo) ? lo : v > hi ? hi : v;
    if (r != v) Log("Settings: [quad] %s=%.3f outside %.2f..%.2f, using %.3f", key, v, lo, hi, r);
    return r;
}

// The [quad] keys of M7 (mbucchia's), after the pre-M7 keys that still work with a warning.
void ApplyPreset(const fs::path& ini, Config& c) {
    std::string name = IniString(ini, L"quad", L"preset", L"balanced");
    if (name.empty()) name = "balanced";
    const presets::Preset* p = nullptr;
    for (const presets::Preset& k : presets::kPresets)
        if (name == k.name) p = &k;
    if (!p) {
        Log("Settings: unknown [quad] preset=\"%s\", using balanced", name.c_str());
        p = &presets::kPresets[1];
    }
    c.preset = p->name;
    c.peripheralMultiplier = p->peripheral;
    c.focusSectionX = p->focusX;
    c.focusSectionY = p->focusY;
    c.fixedSectionX = p->fixedX;
    c.fixedSectionY = p->fixedY;
    std::string given;
    for (const wchar_t* k : {L"peripheral_multiplier", L"horizontal_focus_section", L"vertical_focus_section",
                             L"horizontal_fixed_section", L"vertical_fixed_section"})
        if (IniHas(ini, L"quad", k)) given += (given.empty() ? "" : ", ") + Narrow(k);
    Log("Settings: [quad] preset=%s (peripheral_multiplier %.2f, focus section %.2f x %.2f, fixed section %.2f x %.2f)%s%s",
        p->name, p->peripheral, p->focusX, p->focusY, p->fixedX, p->fixedY, given.empty() ? "" : "; given in the ini: ",
        given.c_str());
}

void ReadQuadView(const fs::path& ini, Config& c) {
    const wchar_t* q = L"quad";
    ApplyPreset(ini, c);
    if (IniHas(ini, q, L"focus_size")) {
        const float s = Ranged("focus_size", IniFloat(ini, q, L"focus_size", 0.5f), 0.1f, 0.9f);
        Log("Settings: WARNING: [quad] focus_size is a pre-M7 key; it sets peripheral_multiplier and the four *_section "
            "keys that are not given to %.3f (the old meaning). Use those keys instead", s);
        if (!IniHas(ini, q, L"peripheral_multiplier")) c.peripheralMultiplier = s;
        c.focusSectionX = c.focusSectionY = c.fixedSectionX = c.fixedSectionY = s;
    }
    if (IniHas(ini, q, L"center_x") || IniHas(ini, q, L"center_y")) {
        c.quadCenterX = IniFloat(ini, q, L"center_x", 0.0f);
        c.quadCenterY = IniFloat(ini, q, L"center_y", 0.0f);
        Log("Settings: WARNING: [quad] center_x/center_y are pre-M7 keys (view direction tangents, added to the fixed "
            "center: %.3f, %.3f); use horizontal_fixed_offset/vertical_fixed_offset instead", c.quadCenterX,
            c.quadCenterY);
    }
    if (IniHas(ini, q, L"feather_px")) {
        if (IniHas(ini, q, L"smoothen_focus_view_edges")) {
            Log("Settings: WARNING: [quad] feather_px (pre-M7) ignored: smoothen_focus_view_edges is given");
        } else {
            c.legacyEdge = true;
            c.quadFeatherPx = IniInt(ini, q, L"feather_px", 128);
            if (c.quadFeatherPx < 0 || c.quadFeatherPx > 1024) {
                Log("Settings: [quad] feather_px=%d outside 0..1024, using 128", c.quadFeatherPx);
                c.quadFeatherPx = 128;
            }
            Log("Settings: WARNING: [quad] feather_px is a pre-M7 key: the old soft edge (%d px after the margin, from 0 "
                "to full focus); use smoothen_focus_view_edges instead", c.quadFeatherPx);
        }
    }
    c.peripheralMultiplier = Ranged("peripheral_multiplier",
                                    IniFloat(ini, q, L"peripheral_multiplier", c.peripheralMultiplier), 0.1f, 1e6f);
    c.focusMultiplier = Ranged("focus_multiplier", IniFloat(ini, q, L"focus_multiplier", c.focusMultiplier), 0.1f, 1e6f);
    c.focusSectionX = Ranged("horizontal_focus_section",
                             IniFloat(ini, q, L"horizontal_focus_section", c.focusSectionX), 0.1f, 0.9f);
    c.focusSectionY = Ranged("vertical_focus_section",
                             IniFloat(ini, q, L"vertical_focus_section", c.focusSectionY), 0.1f, 0.9f);
    c.fixedSectionX = Ranged("horizontal_fixed_section",
                             IniFloat(ini, q, L"horizontal_fixed_section", c.fixedSectionX), 0.1f, 0.9f);
    c.fixedSectionY = Ranged("vertical_fixed_section",
                             IniFloat(ini, q, L"vertical_fixed_section", c.fixedSectionY), 0.1f, 0.9f);
    c.focusOffsetX = Ranged("horizontal_focus_offset", IniFloat(ini, q, L"horizontal_focus_offset", 0.0f), -0.5f, 0.5f);
    c.focusOffsetY = Ranged("vertical_focus_offset", IniFloat(ini, q, L"vertical_focus_offset", 0.0f), -0.5f, 0.5f);
    c.fixedOffsetX = Ranged("horizontal_fixed_offset", IniFloat(ini, q, L"horizontal_fixed_offset", 0.0f), -0.5f, 0.5f);
    c.fixedOffsetY = Ranged("vertical_fixed_offset", IniFloat(ini, q, L"vertical_fixed_offset", 0.0f), -0.5f, 0.5f);
    c.smoothen = Ranged("smoothen_focus_view_edges", IniFloat(ini, q, L"smoothen_focus_view_edges", c.smoothen), 0.0f,
                        0.5f);
}

}  // namespace

double NowMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g_t0).count();
}

std::string LocalTimeStamp() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tm);
    return buf;
}

// Called from code paths outside Guarded, so it must never let an exception reach the game.
void LogRaw(const char* text) {
    try {
        std::lock_guard lock(g_logMutex);
        OpenLogLocked();
        if (g_log) {
            fputs(text, g_log);
            fputc('\n', g_log);
            fflush(g_log);
        }
    } catch (...) {
    }
}

void Log(const char* fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    char line[4200];
    snprintf(line, sizeof(line), "[%10.1f] %s", NowMs(), buf);
    LogRaw(line);
}

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

fs::path ModuleDir() {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ModuleDir), &m);
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(m, buf, MAX_PATH);
    return n > 0 && n < MAX_PATH ? fs::path(buf).parent_path() : fs::path();
}

namespace {

bool g_baseFallback = false;

// A file can be created in `dir` (the game folder may sit where the user cannot write).
bool Writable(const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    HANDLE h = CreateFileW((dir / L".qvfr_write_test").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

}  // namespace

// Never logs: the log itself opens through it.
fs::path BaseDir() {
    if (g_base.empty()) {
        wchar_t env[MAX_PATH] = {};
        DWORD n = GetEnvironmentVariableW(L"QVFR_HOME", env, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            g_base = env;
        } else {
            g_base = ModuleDir() / L"qvfr";
            if (ModuleDir().empty() || !Writable(g_base)) {
                std::error_code ec;
                g_base = fs::temp_directory_path(ec) / L"ams2-qvfr";
                g_baseFallback = true;
            }
        }
    }
    return g_base;
}

bool BaseDirIsFallback() {
    BaseDir();
    return g_baseFallback;
}

fs::path LogDir() { return BaseDir() / L"logs"; }

fs::path LogFile() {
    std::lock_guard lock(g_logMutex);
    OpenLogLocked();
    return g_logFile;
}

fs::path IniFile() { return BaseDir() / L"qvfr.ini"; }
fs::path BenchDir() { return BaseDir() / L"bench"; }

const Config& Cfg() { return g_cfg; }

namespace {

Config ReadConfig(const fs::path& ini) {
    Config c;
    // OpenXR is the default path: only path=openvr selects the Valve DLL.
    const std::string path = IniString(ini, L"runtime", L"path", L"openxr");
    c.pathOpenXr = path != "openvr";
    if (path != "openvr" && path != "openxr") Log("Settings: unknown [runtime] path=\"%s\", using openxr", path.c_str());
    c.openComposite = IniPathValue(ini, L"runtime", L"opencomposite");
    c.openxrLayer = IniInt(ini, L"runtime", L"openxr_layer", 1) != 0;
    c.openxrGazeLayers = IniPathValue(ini, L"runtime", L"openxr_gaze_layers");
    c.fpsHud.enabled = IniInt(ini, L"fps_hud", L"enabled", 0) != 0;
    c.fpsHud.details = IniInt(ini, L"fps_hud", L"details", 1) != 0;
    c.fpsHud.hotkey = IniInt(ini, L"fps_hud", L"hotkey", 1) != 0;
    c.fpsHud.modifier = IniInt(ini, L"fps_hud", L"modifier", c.fpsHud.modifier);
    c.fpsHud.key = IniInt(ini, L"fps_hud", L"key", c.fpsHud.key);
    c.fpsHud.scale = IniFloat(ini, L"fps_hud", L"scale", 1);
    c.fpsHud.position = hud::PositionOf(IniString(ini, L"fps_hud", L"position", L"bottom").c_str());
    c.fpsHud.gazeFade = IniInt(ini, L"fps_hud", L"gaze_fade", 0) != 0;
    c.fpsHud = hud::Sanitize(c.fpsHud);
    const std::string framegen = IniString(ini, L"framegen", L"mode", L"off");
    c.framegenMode = framegen == "auto"     ? FramegenMode::Auto
                     : framegen == "2x"     ? FramegenMode::TwoX
                     : framegen == "repeat" ? FramegenMode::Repeat
                                            : FramegenMode::Off;
    c.framegenBelowPercent = std::clamp(IniInt(ini, L"framegen", L"auto_below_percent", c.framegenBelowPercent), 50, 98);
    c.framegenHeadroomPercent =
        std::clamp(IniInt(ini, L"framegen", L"auto_headroom_percent", c.framegenHeadroomPercent), 10, 50);
    c.framegenFlow = IniInt(ini, L"framegen", L"optical_flow", 1) != 0;
    if (c.framegenMode != FramegenMode::Off)
        Log("Settings: [framegen] mode=%s, auto_below_percent=%d, auto_headroom_percent=%d, optical_flow=%d", framegen.c_str(),
            c.framegenBelowPercent, c.framegenHeadroomPercent, c.framegenFlow);
    else if (framegen != "off")
        Log("Settings: unknown [framegen] mode=\"%s\", using off", framegen.c_str());
    c.wrap = IniInt(ini, L"proxy", L"wrap", 1) != 0;
    c.firstCalls = IniInt(ini, L"log", L"first_calls", c.firstCalls);
    c.statsIntervalS = IniInt(ini, L"log", L"stats_interval_s", c.statsIntervalS);
    c.warningBox = IniInt(ini, L"log", L"warning_box", 1) != 0;
    c.csvAlways = IniInt(ini, L"timing", L"csv_always", 0) != 0;
    c.gpuTiming = IniInt(ini, L"timing", L"gpu", 1) != 0;
    c.benchKeyMod = IniInt(ini, L"benchmark", L"modifier", c.benchKeyMod);
    c.benchKey = IniInt(ini, L"benchmark", L"key", c.benchKey);
    c.benchDelayS = IniFloat(ini, L"benchmark", L"delay_s", c.benchDelayS);
    c.benchDurationS = IniFloat(ini, L"benchmark", L"duration_s", c.benchDurationS);
    c.benchFreezePose = IniInt(ini, L"benchmark", L"freeze_pose", 1) != 0;
    c.benchPoseFile = IniInt(ini, L"benchmark", L"pose_file", 0) != 0;
    c.benchBeep = IniInt(ini, L"benchmark", L"beep", 1) != 0;
    c.benchAutoStartS = IniFloat(ini, L"benchmark", L"auto_start_s", 0.0f);
    c.benchSequence = Narrow(IniPathValue(ini, L"benchmark", L"sequence"));
    c.benchSettleS = IniFloat(ini, L"benchmark", L"settle_s", c.benchSettleS);
    c.gazeRead = IniInt(ini, L"gaze", L"read", 1) != 0;
    std::string mode = IniString(ini, L"experiment", L"mode", L"off");
    if (mode == "focus") {
        c.expMode = ExpMode::Focus;
    } else if (mode == "outer") {
        c.expMode = ExpMode::Outer;
    } else if (mode != "off") {
        Log("Settings: unknown [experiment] mode=\"%s\", using off", mode.c_str());
    }
    c.expFocusSize = IniFloat(ini, L"experiment", L"focus_size", c.expFocusSize);
    if (!(c.expFocusSize >= 0.1f && c.expFocusSize <= 1.0f)) {
        Log("Settings: focus_size=%.3f outside 0.1..1, using 0.5", c.expFocusSize);
        c.expFocusSize = 0.5f;
    }
    c.expCenterX = IniFloat(ini, L"experiment", L"center_x", 0.0f);
    c.expCenterY = IniFloat(ini, L"experiment", L"center_y", 0.0f);
    c.expPad = IniInt(ini, L"experiment", L"pad", 1) != 0;
    c.traceCallers = IniInt(ini, L"trace", L"callers", 0) != 0;
    c.traceDepth = IniInt(ini, L"trace", L"depth", c.traceDepth);
    if (c.traceDepth < 1 || c.traceDepth > 48) {
        Log("Settings: [trace] depth=%d outside 1..48, using 12", c.traceDepth);
        c.traceDepth = 12;
    }
    if (c.traceCallers) Log("Settings: [trace] callers=1 depth=%d (unique caller stacks of key methods)", c.traceDepth);
    std::string quad = IniString(ini, L"quad", L"mode", L"off");
    if (quad == "probe") {
        c.quadMode = QuadMode::Probe;
    } else if (quad == "quad") {
        c.quadMode = QuadMode::Quad;
    } else if (quad != "off") {
        Log("Settings: unknown [quad] mode=\"%s\", using off", quad.c_str());
    }
    c.probeFrames = IniInt(ini, L"quad", L"probe_frames", c.probeFrames);
    if (c.probeFrames < 0 || c.probeFrames > 100) {
        Log("Settings: [quad] probe_frames=%d outside 0..100, using 3", c.probeFrames);
        c.probeFrames = 3;
    }
    c.probeEngine = IniInt(ini, L"quad", L"probe_engine", 1) != 0;
    c.probeD3D = IniInt(ini, L"quad", L"probe_d3d", 1) != 0;
    c.shotKeyMod = IniInt(ini, L"quad", L"shot_modifier", c.shotKeyMod);
    c.shotKey = IniInt(ini, L"quad", L"shot_key", c.shotKey);
    c.shotAutoS = IniFloat(ini, L"quad", L"shot_auto_s", 0.0f);
    c.shotFull = IniInt(ini, L"quad", L"shot_full", 0) != 0;
    c.shotBenchS = std::max(0.0f, IniFloat(ini, L"quad", L"shot_bench_s", 0.0f));
    if (c.quadMode == QuadMode::Quad) ReadQuadView(ini, c);
    c.followGaze = IniInt(ini, L"quad", L"follow_gaze", 1) != 0;
    c.gazeHoldS = IniFloat(ini, L"quad", L"gaze_hold_s", c.gazeHoldS);
    if (!(c.gazeHoldS >= 0.0f && c.gazeHoldS <= 10.0f)) {
        Log("Settings: [quad] gaze_hold_s=%.2f outside 0..10, using 0.6", c.gazeHoldS);
        c.gazeHoldS = 0.6f;
    }
    c.quadCompose = IniInt(ini, L"quad", L"compose", 1) != 0;
    c.quadMarginPx = IniInt(ini, L"quad", L"margin_px", c.quadMarginPx);
    if (c.quadMarginPx < 0 || c.quadMarginPx > 512) {
        Log("Settings: [quad] margin_px=%d outside 0..512, using 0", c.quadMarginPx);
        c.quadMarginPx = 0;
    }
    if (c.quadMode != QuadMode::Off)
        Log("Settings: [quad] mode=%s preset=%s peripheral_multiplier=%.3f focus_multiplier=%.3f focus_section=%.3f x %.3f "
            "fixed_section=%.3f x %.3f focus_offset=(%.3f, %.3f) fixed_offset=(%.3f, %.3f) "
            "smoothen_focus_view_edges=%.3f%s follow_gaze=%d gaze_hold_s=%.2f compose=%d margin_px=%d probe_frames=%d "
            "probe_engine=%d probe_d3d=%d shot_modifier=0x%X shot_key=0x%X shot_auto_s=%.1f shot_full=%d "
            "shot_bench_s=%.1f",
            QuadModeName(c.quadMode), c.preset.c_str(), c.peripheralMultiplier, c.focusMultiplier, c.focusSectionX, c.focusSectionY,
            c.fixedSectionX, c.fixedSectionY, c.focusOffsetX, c.focusOffsetY, c.fixedOffsetX, c.fixedOffsetY,
            c.smoothen, c.legacyEdge ? " (overridden by the pre-M7 feather_px)" : "", c.followGaze, c.gazeHoldS,
            c.quadCompose, c.quadMarginPx, c.probeFrames, c.probeEngine, c.probeD3D, c.shotKeyMod, c.shotKey,
            c.shotAutoS, c.shotFull, c.shotBenchS);
    if (c.quadMode == QuadMode::Quad && c.expMode != ExpMode::Off) {
        Log("Settings: [experiment] mode=%s ignored: [quad] mode=quad sets the size and projection itself",
            ExpModeName(c.expMode));
        c.expMode = ExpMode::Off;
    }
    c.overlay = IniInt(ini, L"debug", L"overlay", 0) != 0;
    c.overlayKeyMod = IniInt(ini, L"debug", L"overlay_modifier", c.overlayKeyMod);
    c.overlayKey = IniInt(ini, L"debug", L"overlay_key", c.overlayKey);
    c.freezeKeyMod = IniInt(ini, L"debug", L"freeze_modifier", c.freezeKeyMod);
    c.freezeKey = IniInt(ini, L"debug", L"freeze_key", c.freezeKey);
    c.outerKeyMod = IniInt(ini, L"debug", L"outer_modifier", c.outerKeyMod);
    c.outerKey = IniInt(ini, L"debug", L"outer_key", c.outerKey);
    c.gazeKeyMod = IniInt(ini, L"debug", L"gaze_modifier", c.gazeKeyMod);
    c.gazeKey = IniInt(ini, L"debug", L"gaze_key", c.gazeKey);
    c.clones = IniInt(ini, L"debug", L"clones", 1) != 0;
    c.clonesKeyMod = IniInt(ini, L"debug", L"clones_modifier", c.clonesKeyMod);
    c.clonesKey = IniInt(ini, L"debug", L"clones_key", c.clonesKey);
    c.focusCull = IniInt(ini, L"debug", L"focus_cull", 1) != 0;
    c.cullKeyMod = IniInt(ini, L"debug", L"cull_modifier", c.cullKeyMod);
    c.cullKey = IniInt(ini, L"debug", L"cull_key", c.cullKey);
    c.sunEffects = IniInt(ini, L"debug", L"sun_effects", 1) != 0;
    c.sunKeyMod = IniInt(ini, L"debug", L"sun_effects_modifier", c.sunKeyMod);
    c.sunKey = IniInt(ini, L"debug", L"sun_effects_key", c.sunKey);
    c.bonnetFromOuter = IniInt(ini, L"debug", L"bonnet_from_outer", 1) != 0;
    c.liveTrackFix = IniInt(ini, L"debug", L"live_track_fix", 1) != 0;
    c.taaViews = IniInt(ini, L"debug", L"taa_views", 1) != 0;
    c.taaViewsKeyMod = IniInt(ini, L"debug", L"taa_views_modifier", c.taaViewsKeyMod);
    c.taaViewsKey = IniInt(ini, L"debug", L"taa_views_key", c.taaViewsKey);
    c.taaMotionFix = IniInt(ini, L"debug", L"taa_motion_fix", 1) != 0;
    c.taaMotionFixKey = IniInt(ini, L"debug", L"taa_motion_fix_key", c.taaMotionFixKey);
    c.resolveTable = IniInt(ini, L"debug", L"resolve_table", 1) != 0;
    c.resolveFail = Narrow(IniPathValue(ini, L"debug", L"resolve_fail"));
    c.resolveTest = IniInt(ini, L"debug", L"resolve_test", 0) != 0;
    c.taskProfile = IniInt(ini, L"debug", L"task_profile", 0) != 0;
    c.hookProfile = IniInt(ini, L"debug", L"hook_profile", 0) != 0;
    c.framegenInputs = IniInt(ini, L"debug", L"framegen_inputs", 0) != 0;
    c.framegenHead = IniInt(ini, L"debug", L"framegen_head", 1) != 0;
    c.framegenSharp = IniInt(ini, L"debug", L"framegen_sharp", 1) != 0;
    c.framegenCaptureKey = IniInt(ini, L"debug", L"framegen_capture_key", 0);
    c.clonesMapCache = IniInt(ini, L"debug", L"clones_map_cache", 1) != 0;
    c.mvrBindSkip = IniInt(ini, L"debug", L"mvr_bind_skip", 1) != 0;
    c.mvrStateTrack = std::clamp(IniInt(ini, L"debug", L"mvr_state_track", 1), 0, 2);
    c.clonesViewportFix = IniInt(ini, L"debug", L"clones_viewport_fix", 1) != 0;
    c.clonesBindFix = IniInt(ini, L"debug", L"clones_bind_fix", 1) != 0;
    c.shotClones = IniInt(ini, L"debug", L"shot_clones", 0) != 0;
    const std::string mvr = IniString(ini, L"mvr", L"mode", L"mvr");
    c.mvr = mvr != "off";
    c.mvrInstancing = mvr == "instancing";
    if (mvr != "off" && mvr != "mvr" && !c.mvrInstancing) Log("Settings: unknown [mvr] mode=\"%s\", using mvr", mvr.c_str());
    c.mvrVsPatch = c.mvr && IniInt(ini, L"debug", L"mvr_vs_patch", 1) != 0;
    c.mvrVsView0 = IniInt(ini, L"debug", L"mvr_vs_view0", 1) != 0;
    c.mvrPsPatch = c.mvr && IniInt(ini, L"debug", L"mvr_ps_patch", 1) != 0;
    c.mvrGbuffer = c.mvr && IniInt(ini, L"debug", L"mvr_gbuffer", 1) != 0;
    c.mvrKeyMod = IniInt(ini, L"debug", L"mvr_modifier", c.mvrKeyMod);
    c.mvrKey = IniInt(ini, L"debug", L"mvr_key", c.mvrKey);
    c.mvrJitterFix = IniInt(ini, L"debug", L"mvr_jitter_fix", 1) != 0;
    c.mvrModeKey = IniInt(ini, L"debug", L"mvr_mode_key", IniInt(ini, L"debug", L"mvr_late_key", c.mvrModeKey));
    c.mvrDepthBias = std::clamp(IniInt(ini, L"debug", L"mvr_depth_bias", c.mvrDepthBias), 0, 1 << 20);
    c.mvrDepthSlope = std::clamp(IniFloat(ini, L"debug", L"mvr_depth_slope", c.mvrDepthSlope), 0.0f, 16.0f);
    c.mvrDepthDilate = IniInt(ini, L"debug", L"mvr_depth_dilate", c.mvrDepthDilate ? 1 : 0) != 0;
    c.mvrEarly = std::clamp(IniInt(ini, L"debug", L"mvr_early", 1), 0, 5);
    c.mvrEarlyKey = IniInt(ini, L"debug", L"mvr_early_key", c.mvrEarlyKey);
    c.mvrMapKey = IniInt(ini, L"debug", L"mvr_map_key", c.mvrMapKey);
    c.srProbeKeyMod = IniInt(ini, L"debug", L"sr_probe_modifier", c.srProbeKeyMod);
    c.srProbeKey = IniInt(ini, L"debug", L"sr_probe_key", c.srProbeKey);
    c.srCbFix = IniInt(ini, L"debug", L"sr_cb_fix", 1) != 0;
    c.srCbFixKey = IniInt(ini, L"debug", L"sr_cb_fix_key", c.srCbFixKey);
    if (c.srProbeKey || !c.srCbFix || c.srCbFixKey)
        Log("Settings: [debug] sr_probe_modifier=0x%X sr_probe_key=0x%X sr_cb_fix=%d sr_cb_fix_key=0x%X", c.srProbeKeyMod,
            c.srProbeKey, c.srCbFix, c.srCbFixKey);
    c.samplerLog = IniInt(ini, L"debug", L"sampler_log", 1) != 0;
    if (!c.samplerLog) Log("Settings: [debug] sampler_log=0");
    c.mvrShotCompare = IniInt(ini, L"debug", L"mvr_shot_compare", 0) != 0;
    c.mvrForwardTest = IniInt(ini, L"debug", L"mvr_forward_test", 0) != 0;
    c.mvrForward = IniInt(ini, L"debug", L"mvr_forward", 1) != 0;
    c.mvrForwardKey = IniInt(ini, L"debug", L"mvr_forward_key", c.mvrForwardKey);
    c.mvrForwardDepth = std::clamp(IniInt(ini, L"debug", L"mvr_forward_depth", 3), 0, 3);
    c.mvrForwardDepthKey = IniInt(ini, L"debug", L"mvr_forward_depth_key", c.mvrForwardDepthKey);
    c.testKeyMod = IniInt(ini, L"debug", L"test_modifier", c.testKeyMod);
    c.testKey = IniInt(ini, L"debug", L"test_key", c.testKey);
    if (c.testKey)
        Log("Settings: [debug] test hotkey 0x%X + 0x%X steps through %d test scenarios (0: as in the ini)%s",
            c.testKeyMod, c.testKey, TestScenarioCount(), kDiagBuild ? "; diagnostic build" : "");
    c.mvrVelocity = IniInt(ini, L"debug", L"mvr_velocity", 1) != 0;
    c.mvrVelocityKey = IniInt(ini, L"debug", L"mvr_velocity_key", c.mvrVelocityKey);
    c.mvrVelocitySkip = IniInt(ini, L"debug", L"mvr_velocity_skip", 1) != 0;
    c.mvrOutlierPx = std::max(0.0f, IniFloat(ini, L"debug", L"mvr_outlier_px", c.mvrOutlierPx));
    c.mvrOuterVelCons = IniInt(ini, L"debug", L"mvr_outer_vel_cons", 1) != 0;
    c.mvrVelocitySkipKey = IniInt(ini, L"debug", L"mvr_velocity_skip_key", c.mvrVelocitySkipKey);
    c.mvrGbufferPs = IniInt(ini, L"debug", L"mvr_gbuffer_ps", 1) != 0;
    c.mvrGbufferPsKey = IniInt(ini, L"debug", L"mvr_gbuffer_ps_key", c.mvrGbufferPsKey);
    c.mvrDirectExtract = IniInt(ini, L"debug", L"mvr_direct_extract", 1) != 0;
    c.mvrCorner = IniInt(ini, L"debug", L"mvr_corner", 1) != 0;
    c.mvrDirectExtractKey = IniInt(ini, L"debug", L"mvr_direct_extract_key", c.mvrDirectExtractKey);
    c.mvrNativeTargets = IniInt(ini, L"debug", L"mvr_native_targets", 1) != 0;
    c.mvrNativeKey = IniInt(ini, L"debug", L"mvr_native_key", c.mvrNativeKey);
    c.mvrMsColorSkip = IniInt(ini, L"debug", L"mvr_ms_color_skip", 1) != 0;
    c.mvrMsColorSkipKey = IniInt(ini, L"debug", L"mvr_ms_color_skip_key", c.mvrMsColorSkipKey);
    c.mvrMsSlices = IniInt(ini, L"debug", L"mvr_ms_slices", 1) != 0;
    c.mvrForwardOther = IniInt(ini, L"debug", L"mvr_forward_other", 1) != 0;
    c.mvrGbufferWithForward = IniInt(ini, L"debug", L"mvr_gbuffer_with_forward", 1) != 0;
    c.mvrGbufferSlices = IniInt(ini, L"debug", L"mvr_gbuffer_slices", 1) != 0;
    c.mvrPsDump = IniInt(ini, L"debug", L"mvr_ps_dump", 0) != 0;
    c.mvrLiveTrackSkip = IniInt(ini, L"debug", L"mvr_livetrack_skip", 1) != 0;
    c.mvrLiveTrackSkipKey = IniInt(ini, L"debug", L"mvr_livetrack_skip_key", c.mvrLiveTrackSkipKey);
    c.mvrLiveTrackEarly = IniInt(ini, L"debug", L"mvr_livetrack_early", 1) != 0;
    c.mvrEmptyQueue = IniInt(ini, L"debug", L"mvr_empty_queue", 0) != 0;
    c.queueBreakdown = IniInt(ini, L"debug", L"queue_breakdown", 0) != 0;
    c.mvrVelocityRecordSkip = IniInt(ini, L"debug", L"mvr_velocity_record_skip", 1) != 0;
    if (c.quadMode == QuadMode::Quad)
        Log("Settings: [debug] overlay=%d overlay_modifier=0x%X overlay_key=0x%X freeze_modifier=0x%X freeze_key=0x%X "
            "outer_modifier=0x%X outer_key=0x%X gaze_modifier=0x%X gaze_key=0x%X clones=%d clones_modifier=0x%X "
            "clones_key=0x%X clones_viewport_fix=%d clones_bind_fix=%d shot_clones=%d focus_cull=%d cull_modifier=0x%X "
            "cull_key=0x%X sun_effects=%d sun_effects_modifier=0x%X sun_effects_key=0x%X taa_views=%d "
            "taa_views_modifier=0x%X taa_views_key=0x%X taa_motion_fix=%d taa_motion_fix_key=0x%X task_profile=%d "
            "hook_profile=%d clones_map_cache=%d mvr_bind_skip=%d mvr_state_track=%d mvr_vs_patch=%d "
            "mvr_vs_view0=%d mvr_ps_patch=%d mvr_gbuffer=%d mvr_modifier=0x%X mvr_key=0x%X mvr_jitter_fix=%d mvr_mode_key=0x%X mvr_depth_bias=%d mvr_depth_slope=%.3f mvr_depth_dilate=%d "
            "mvr_early=%d mvr_early_key=0x%X mvr_map_key=0x%X mvr_shot_compare=%d mvr_forward_test=%d "
            "mvr_forward=%d mvr_forward_key=0x%X mvr_forward_depth=%d mvr_forward_depth_key=0x%X mvr_velocity=%d "
            "mvr_velocity_key=0x%X mvr_velocity_skip=%d mvr_velocity_skip_key=0x%X mvr_gbuffer_ps=%d "
            "mvr_gbuffer_ps_key=0x%X mvr_direct_extract=%d mvr_direct_extract_key=0x%X mvr_native_targets=%d "
            "mvr_native_key=0x%X mvr_ms_color_skip=%d mvr_ms_color_skip_key=0x%X mvr_ms_slices=%d mvr_forward_other=%d mvr_gbuffer_with_forward=%d "
            "mvr_gbuffer_slices=%d mvr_livetrack_skip=%d mvr_livetrack_skip_key=0x%X mvr_livetrack_early=%d mvr_empty_queue=%d queue_breakdown=%d mvr_velocity_record_skip=%d",
            c.overlay, c.overlayKeyMod, c.overlayKey, c.freezeKeyMod, c.freezeKey, c.outerKeyMod, c.outerKey,
            c.gazeKeyMod, c.gazeKey, c.clones, c.clonesKeyMod, c.clonesKey, c.clonesViewportFix, c.clonesBindFix,
            c.shotClones, c.focusCull, c.cullKeyMod, c.cullKey, c.sunEffects, c.sunKeyMod, c.sunKey, c.taaViews,
            c.taaViewsKeyMod, c.taaViewsKey, c.taaMotionFix, c.taaMotionFixKey, c.taskProfile, c.hookProfile, c.clonesMapCache, c.mvrBindSkip, c.mvrStateTrack, c.mvrVsPatch, c.mvrVsView0, c.mvrPsPatch, c.mvrGbuffer, c.mvrKeyMod, c.mvrKey,
            c.mvrJitterFix, c.mvrModeKey, c.mvrDepthBias, c.mvrDepthSlope, c.mvrDepthDilate,
            c.mvrEarly, c.mvrEarlyKey, c.mvrMapKey, c.mvrShotCompare, c.mvrForwardTest, c.mvrForward,
            c.mvrForwardKey, c.mvrForwardDepth, c.mvrForwardDepthKey, c.mvrVelocity, c.mvrVelocityKey,
            c.mvrVelocitySkip, c.mvrVelocitySkipKey, c.mvrGbufferPs, c.mvrGbufferPsKey, c.mvrDirectExtract,
            c.mvrDirectExtractKey, c.mvrNativeTargets, c.mvrNativeKey, c.mvrMsColorSkip, c.mvrMsColorSkipKey, c.mvrMsSlices,
            c.mvrForwardOther, c.mvrGbufferWithForward, c.mvrGbufferSlices, c.mvrLiveTrackSkip, c.mvrLiveTrackSkipKey, c.mvrLiveTrackEarly, c.mvrEmptyQueue, c.queueBreakdown, c.mvrVelocityRecordSkip);
    const std::string dlaa = IniString(ini, L"dlaa", L"mode", L"off");
    c.dlaa = dlaa == "dlaa" || dlaa == "dlss";
    c.dlaaSr = dlaa == "dlss";
    if (dlaa != "off" && dlaa != "dlaa" && dlaa != "dlss")
        Log("Settings: unknown [dlaa] mode=\"%s\", using off", dlaa.c_str());
    c.dlaaRenderScale = std::clamp(IniFloat(ini, L"dlaa", L"render_scale", c.dlaaRenderScale), 0.33f, 1.0f);
    c.dlaaOuterRenderScale =
        std::clamp(IniFloat(ini, L"dlaa", L"outer_render_scale", c.dlaaRenderScale), 0.33f, 1.0f);
    c.dlaaFocusRenderScale =
        std::clamp(IniFloat(ini, L"dlaa", L"focus_render_scale", c.dlaaRenderScale), 0.33f, 1.0f);
    if (c.dlaa && !c.dlaaSr) c.dlaaRenderScale = c.dlaaOuterRenderScale = c.dlaaFocusRenderScale = 1.0f;  // DLAA
    // K: NVIDIA's DLAA default and far cheaper than M in quad views (benchmark: 9.7 against 17.1 ms of GPU time per
    // frame). F is outer's default: about half of K's evaluation time.
    constexpr int kOuterDefaultPreset = 6;  // F
    const auto presetValue = [](const char* key, const std::string& v, int fallback) {
        if (v == "default") return 0;
        if (v.size() == 1 && v[0] >= 'a' && v[0] <= 'o') return v[0] - 'a' + 1;  // NVSDK_NGX_DLSS_Hint_Render_Preset: A = 1 ... K = 11
        Log("Settings: unknown [dlaa] %s=\"%s\", ignored", key, v.c_str());
        return fallback;
    };
    const std::string preset = IniString(ini, L"dlaa", L"preset", L"k");
    c.dlaaPreset = presetValue("preset", preset, c.dlaaPreset);
    // Quad views: each kind of view can have its own model; an absent or empty key gives F for outer and follows preset
    // for focus.
    const std::string outerPreset = IniString(ini, L"dlaa", L"outer_preset", L"");
    const std::string focusPreset = IniString(ini, L"dlaa", L"focus_preset", L"");
    c.dlaaOuterPreset = outerPreset.empty() ? kOuterDefaultPreset : presetValue("outer_preset", outerPreset, kOuterDefaultPreset);
    c.dlaaFocusPreset = focusPreset.empty() ? c.dlaaPreset : presetValue("focus_preset", focusPreset, c.dlaaPreset);
    c.dlaaJitterScaleX = IniFloat(ini, L"dlaa", L"jitter_scale_x", c.dlaaJitterScaleX);
    c.dlaaJitterScaleY = IniFloat(ini, L"dlaa", L"jitter_scale_y", c.dlaaJitterScaleY);
    c.dlaaMvJittered = IniInt(ini, L"dlaa", L"mv_jittered", 0) != 0;
    c.dlaaJitter = std::clamp(IniInt(ini, L"dlaa", L"jitter", c.dlaaJitter), 0, 2);
    c.dlaaMipBias = IniInt(ini, L"dlaa", L"mip_bias", 1) != 0;
    c.dlaaMipBiasOffset = std::clamp(IniFloat(ini, L"dlaa", L"mip_bias_offset", 0.0f), -1.0f, 1.0f);
    c.dlaaSkipLocks = IniInt(ini, L"dlaa", L"skip_locks", 1) != 0;
    c.dlaaExposureScale = IniFloat(ini, L"dlaa", L"exposure_scale", c.dlaaExposureScale);
    if (c.dlaaExposureScale <= 0) c.dlaaExposureScale = 1.0f;
    c.dlaaBiasMask = std::clamp(IniFloat(ini, L"dlaa", L"bias_mask", c.dlaaBiasMask), 0.0f, 1.0f);
    c.dlaaKeyMod = IniInt(ini, L"dlaa", L"modifier", c.dlaaKeyMod);
    c.dlaaKey = IniInt(ini, L"dlaa", L"key", c.dlaaKey);
    c.dlaaCockpitTaa = std::clamp(IniInt(ini, L"dlaa", L"cockpit_taa", c.dlaaCockpitTaa), 0, 2);
    c.dlaaDisplayPass = IniInt(ini, L"dlaa", L"display_pass", c.dlaaDisplayPass ? 1 : 0) != 0;
    c.dlaaOuterDisplayPass = IniInt(ini, L"dlaa", L"outer_display_pass", c.dlaaOuterDisplayPass ? 1 : 0) != 0;
    c.dlaaDisplayPassMinScale =
        std::clamp(IniFloat(ini, L"dlaa", L"display_pass_min_scale", c.dlaaDisplayPassMinScale), 0.0f, 1.0f);
    c.dlaaDisplayEdge = std::clamp(IniInt(ini, L"dlaa", L"display_pass_edge", c.dlaaDisplayEdge), 0, 2);
    const std::string upscaler = IniString(ini, L"dlaa", L"upscaler", L"dlss");
    c.dlaaUpscaler = upscaler == "fsr" ? 1 : 0;
    if (upscaler != "dlss" && upscaler != "fsr")
        Log("Settings: unknown [dlaa] upscaler=\"%s\", using dlss", upscaler.c_str());
    c.dlaaFsrVersion = IniInt(ini, L"dlaa", L"fsr_version", c.dlaaFsrVersion) == 3 ? 3 : 0;
    c.dlaaFsrSharpness = std::clamp(IniFloat(ini, L"dlaa", L"fsr_sharpness", c.dlaaFsrSharpness), 0.0f, 1.0f);
    c.dlaaFsrNear = std::clamp(IniFloat(ini, L"dlaa", L"fsr_near", c.dlaaFsrNear), 1e-4f, 10.0f);
    c.dlaaFsrFar = IniFloat(ini, L"dlaa", L"fsr_far", c.dlaaFsrFar);
    c.dlaaFsrFar = c.dlaaFsrFar > 0 ? std::clamp(c.dlaaFsrFar, 100.0f, 1e7f) : 0.0f;
    if (c.dlaa)
        Log("Settings: [dlaa] upscaler=%s fsr_version=%d fsr_sharpness=%.2f fsr_near=%g fsr_far=%g", c.dlaaUpscaler ? "fsr" : "dlss",
            c.dlaaFsrVersion, c.dlaaFsrSharpness, c.dlaaFsrNear, c.dlaaFsrFar);
    c.windscreenDepth = std::clamp(IniInt(ini, L"dlaa", L"windscreen_depth", c.windscreenDepth), 0, 3);
    Log("Settings: [dlaa] windscreen_depth=%d", c.windscreenDepth);
    if (c.dlaa)
        Log("Settings: [dlaa] mode=%s render_scale=%.3f outer_render_scale=%.3f focus_render_scale=%.3f preset=%s "
            "outer_preset=%s focus_preset=%s jitter_scale=(%.3f, %.3f) mv_jittered=%d jitter=%d "
            "exposure_scale=%.4f bias_mask=%.2f skip_locks=%d modifier=0x%X key=0x%X cockpit_taa=%d display_pass=%d "
            "outer_display_pass=%d display_pass_min_scale=%.2f display_pass_edge=%d mip_bias=%d mip_bias_offset=%.3f",
            c.dlaaSr ? "dlss" : "dlaa", c.dlaaRenderScale, c.dlaaOuterRenderScale, c.dlaaFocusRenderScale,
            preset.c_str(), outerPreset.empty() ? "f" : outerPreset.c_str(),
            focusPreset.empty() ? preset.c_str() : focusPreset.c_str(), c.dlaaJitterScaleX, c.dlaaJitterScaleY,
            c.dlaaMvJittered, c.dlaaJitter, c.dlaaExposureScale, c.dlaaBiasMask, c.dlaaSkipLocks, c.dlaaKeyMod,
            c.dlaaKey, c.dlaaCockpitTaa, c.dlaaDisplayPass ? 1 : 0, c.dlaaOuterDisplayPass ? 1 : 0,
            c.dlaaDisplayPassMinScale, c.dlaaDisplayEdge, c.dlaaMipBias ? 1 : 0, c.dlaaMipBiasOffset);
    const std::string nr = IniString(ini, L"nr", L"mode", L"off");
    c.nrMode = nr == "focus" ? 1 : nr == "final" ? 2 : 0;
    if (nr != "off" && nr != "focus" && nr != "final") Log("Settings: unknown [nr] mode=\"%s\", using off", nr.c_str());
    c.nrKeyMod = IniInt(ini, L"nr", L"modifier", c.nrKeyMod);
    c.nrKey = IniInt(ini, L"nr", L"key", c.nrKey);
    c.nrTestKey = IniInt(ini, L"nr", L"test_key", c.nrTestKey);
    c.nrModel = IniInt(ini, L"nr", L"model", 1) != 0;
    c.nrIntensity = std::clamp(IniFloat(ini, L"nr", L"intensity", c.nrIntensity), 0.0f, 2.0f);
    c.nrStyle = std::clamp(IniInt(ini, L"nr", L"style", c.nrStyle), 0, 16);
    c.nrPreset = std::clamp(IniInt(ini, L"nr", L"preset", c.nrPreset), 0, 16);
    c.nrAutoMask = IniInt(ini, L"nr", L"auto_mask", 1) != 0;
    c.nrUiCorrection = IniInt(ini, L"nr", L"ui_correction", 1) != 0;
    c.nrLocalTone = std::clamp(IniFloat(ini, L"nr", L"local_tone", c.nrLocalTone), 0.0f, 2.0f);
    c.nrLocalStructure = std::clamp(IniFloat(ini, L"nr", L"local_structure", c.nrLocalStructure), 0.0f, 2.0f);
    c.nrSkinStructure = IniFloat(ini, L"nr", L"skin_structure", c.nrSkinStructure);
    c.nrSkinStructure = c.nrSkinStructure < 0 ? -1.0f : (std::min)(c.nrSkinStructure, 1.0f);
    c.nrLiveTuning = IniInt(ini, L"nr", L"live_tuning", 1) != 0;
    c.nrDebug = std::clamp(IniInt(ini, L"nr", L"debug", 0), 0, 1);
    c.nrStrength = std::clamp(IniFloat(ini, L"nr", L"strength", 1.0f), 0.0f, 5.0f);
    c.nrOuter = IniInt(ini, L"nr", L"outer", 1) != 0;
    c.nrBatch = IniInt(ini, L"nr", L"batch", 1) != 0;
    const float outerRes = std::clamp(IniFloat(ini, L"nr", L"outer_resolution", 0.5f), 0.25f, 1.0f);
    c.nrOuterStep = std::clamp((int)(1.0f / outerRes + 0.5f), 1, 4);
    c.nrOuterAreaPct = std::clamp((int)(IniFloat(ini, L"nr", L"outer_area", 1.0f) * 100.0f + 0.5f), 50, 100);
    const std::string outerAtlas = IniString(ini, L"nr", L"outer_atlas", L"shared");
    c.nrOuterSeparate = outerAtlas == "separate";
    if (outerAtlas != "shared" && outerAtlas != "separate")
        Log("Settings: unknown [nr] outer_atlas=\"%s\", using shared", outerAtlas.c_str());
    c.nrInputScale = IniFloat(ini, L"nr", L"input_scale", c.nrInputScale);
    if (c.nrInputScale <= 0) c.nrInputScale = 1.0f;
    c.nrTonemap = std::clamp(IniInt(ini, L"nr", L"tonemap", c.nrTonemap), 0, 2);
    c.nrMotion = IniInt(ini, L"nr", L"motion_vectors", 1) != 0;
    c.nrDepth = std::clamp(IniInt(ini, L"nr", L"depth", c.nrDepth), 0, 2);
    c.nrDepthK = std::clamp(IniFloat(ini, L"nr", L"depth_k", c.nrDepthK), 1e-7f, 1.0f);
    const std::string transfer = IniString(ini, L"nr", L"transfer", L"ratio");
    c.nrTransfer = transfer == "inverse" ? 0 : 1;
    if (transfer != "ratio" && transfer != "inverse")
        Log("Settings: unknown [nr] transfer=\"%s\", using ratio", transfer.c_str());
    const std::string ngx = IniString(ini, L"nr", L"ngx", L"auto");
    c.nrNgx = ngx == "core" ? 1 : ngx == "direct" ? 2 : 0;
    if (ngx != "auto" && ngx != "core" && ngx != "direct") Log("Settings: unknown [nr] ngx=\"%s\", using auto", ngx.c_str());
    const std::string app = IniString(ini, L"nr", L"app_id", L"");
    if (!app.empty()) c.nrAppId = strtoull(app.c_str(), nullptr, 0);
    if (c.nrMode)
        Log("Settings: [nr] mode=%s model=%d intensity=%.2f style=%d preset=%d auto_mask=%d ui_correction=%d "
            "debug=%d strength=%.2f outer=%d batch=%d outer_resolution=1/%d outer_area=%d%% outer_atlas=%s "
            "input_scale=%g tonemap=%d transfer=%s motion_vectors=%d depth=%d depth_k=%g ngx=%s app_id=0x%llX modifier=0x%X key=0x%X "
            "test_key=0x%X (prototype NR-P1)",
            c.nrMode == 2 ? "final" : "focus", c.nrModel, c.nrIntensity, c.nrStyle, c.nrPreset, c.nrAutoMask,
            c.nrUiCorrection, c.nrDebug, c.nrStrength, c.nrOuter, c.nrBatch, c.nrOuterStep, c.nrOuterAreaPct,
            c.nrOuterSeparate ? "separate" : "shared", c.nrInputScale, c.nrTonemap,
            c.nrTransfer ? "ratio" : "inverse", c.nrMotion, c.nrDepth, c.nrDepthK, ngx.c_str(),
            c.nrAppId, c.nrKeyMod, c.nrKey, c.nrTestKey);
    if (c.nrMode)
        Log("Settings: [nr] local_tone=%.2f local_structure=%.2f skin_structure=%.2f live_tuning=%d",
            c.nrLocalTone, c.nrLocalStructure, c.nrSkinStructure, c.nrLiveTuning);
    c.panelKeyMod = IniInt(ini, L"panel", L"modifier", c.panelKeyMod);
    c.panelKey = IniInt(ini, L"panel", L"key", c.panelKey);
    c.panelWidthM = std::clamp(IniFloat(ini, L"panel", L"width_m", c.panelWidthM), 0.1f, 2.0f);
    c.panelDistanceM = std::clamp(IniFloat(ini, L"panel", L"distance_m", c.panelDistanceM), 0.2f, 3.0f);
    c.panelDownM = std::clamp(IniFloat(ini, L"panel", L"down_m", c.panelDownM), -1.0f, 1.0f);
    c.panelTiltDeg = std::clamp(IniFloat(ini, L"panel", L"tilt_deg", c.panelTiltDeg), -60.0f, 60.0f);
    if (c.nrMode)
        Log("Settings: [panel] modifier=0x%X key=0x%X width_m=%.2f distance_m=%.2f down_m=%.2f tilt_deg=%.0f",
            c.panelKeyMod, c.panelKey, c.panelWidthM, c.panelDistanceM, c.panelDownM, c.panelTiltDeg);
    c.testFaultFrames = IniInt(ini, L"test", L"fault_frames", 0);
    if (c.testFaultFrames > 0) Log("Settings: [test] fault_frames=%d (deliberate fault for testing)", c.testFaultFrames);
    return c;
}


FILETIME g_iniTime{};
double g_iniCheckMs = 0;

// ---------------------------------------------------------------- test scenarios ([debug] test_key)
// One hotkey for an in-game test: each press goes to the next scenario, which sets live settings over the ini's (the
// modules pick the change up as from a live reload); after the last one it is the ini again. The table is the current
// test's and changes with it.
Config g_iniCfg;  // g_cfg as the ini has it (LoadConfig, ReloadConfig), before the scenario
int g_testStep = 0;
bool g_testKeyDown = false;
struct TestScenario {
    const char* name;
    void (*apply)(Config&);
    const char* switches = "";  // quad switches (TestScenarioSwitches)
};
#ifdef QVFR_DIAG_BUILD
// The beta tester's run: modules off one after another; the first step where a problem goes away points at the module.
// A switch that cannot take effect (no DLSS: dlss_game_taa) is logged as not set and the rest of the step applies.
const TestScenario kTestScenarios[] = {
    {"the tester's settings", [](Config&) {}},
    {"the game's TAA instead of DLAA", [](Config&) {}, "dlss_game_taa=1"},
    {"+ focus culling off", [](Config&) {}, "dlss_game_taa=1,focus_cull=0"},
    {"+ clones off", [](Config&) {}, "dlss_game_taa=1,focus_cull=0,clones=0"},
    {"+ sun effects off", [](Config&) {}, "dlss_game_taa=1,focus_cull=0,clones=0,sun_effects=0"},
    {"+ TAA views off", [](Config&) {}, "dlss_game_taa=1,focus_cull=0,clones=0,sun_effects=0,taa_views=0"},
    {"outer only (no focus)", [](Config&) {},
     "dlss_game_taa=1,focus_cull=0,clones=0,sun_effects=0,taa_views=0,outer_only=1"},
};
#else
const TestScenario kTestScenarios[] = {
    {"frame generation 2x", [](Config& c) { c.framegenMode = FramegenMode::TwoX; }},
    {"2x as before: no head move, not sharp",
     [](Config& c) {
         c.framegenMode = FramegenMode::TwoX;
         c.framegenHead = c.framegenSharp = false;
     }},
    {"2x without the head move",
     [](Config& c) {
         c.framegenMode = FramegenMode::TwoX;
         c.framegenHead = false;
     }},
    {"frame generation off", [](Config& c) { c.framegenMode = FramegenMode::Off; }},
};
#endif
constexpr int kTestScenarioCount = (int)(sizeof(kTestScenarios) / sizeof(kTestScenarios[0]));
// The settings any scenario sets, back to the ini's before the next one applies (c.field = ini.field for each).
void RestoreTestFields(Config& c, const Config& ini) {
    c.framegenMode = ini.framegenMode;
    c.framegenFlow = ini.framegenFlow;
    c.framegenHead = ini.framegenHead;
    c.framegenSharp = ini.framegenSharp;
}

void NoteIniTime() {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (GetFileAttributesExW(IniFile().c_str(), GetFileExInfoStandard, &a)) g_iniTime = a.ftLastWriteTime;
}

}  // namespace

const Config& IniCfg() { return g_iniCfg; }

void EditCfg(const std::function<void(Config&)>& edit) {
    edit(g_cfg);
    hud::Configure(g_cfg.fpsHud);
}

void LoadConfig() {
    std::error_code ec;
    fs::create_directories(BaseDir(), ec);
    fs::path ini = IniFile();
    if (!fs::exists(ini, ec)) {
        if (FILE* f = _wfopen(ini.c_str(), L"wb")) {
            fwrite(kDefaultIni, 1, sizeof(kDefaultIni) - 1, f);
            fclose(f);
            Log("Created default %s", Narrow(ini.wstring()).c_str());
        }
    }
    NoteIniTime();
    Config c = ReadConfig(ini);
    g_cfg = c;
    g_iniCfg = c;
    hud::Configure(c.fpsHud);
    Log("Settings %s: [runtime] path=%s opencomposite=\"%s\" openxr_layer=%d", Narrow(ini.wstring()).c_str(),
        c.pathOpenXr ? "openxr" : "openvr", Narrow(c.openComposite).c_str(), c.openxrLayer);
    Log("Settings %s: wrap=%d first_calls=%d stats_interval_s=%d csv_always=%d gpu=%d | benchmark: modifier=0x%X key=0x%X "
        "delay_s=%.1f duration_s=%.1f freeze_pose=%d pose_file=%d beep=%d auto_start_s=%.1f settle_s=%.1f sequence=\"%s\" | "
        "gaze read=%d | experiment: mode=%s "
        "focus_size=%.3f center=(%.3f, %.3f) pad=%d",
        Narrow(ini.wstring()).c_str(), c.wrap, c.firstCalls, c.statsIntervalS, c.csvAlways, c.gpuTiming, c.benchKeyMod,
        c.benchKey,
        c.benchDelayS, c.benchDurationS, c.benchFreezePose, c.benchPoseFile, c.benchBeep, c.benchAutoStartS,
        c.benchSettleS, c.benchSequence.c_str(), c.gazeRead, ExpModeName(c.expMode), c.expFocusSize, c.expCenterX, c.expCenterY, c.expPad);
}

bool ReloadConfig(bool force) {
    const double now = NowMs();
    if (!force && now - g_iniCheckMs < 1000) return false;
    g_iniCheckMs = now;
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(IniFile().c_str(), GetFileExInfoStandard, &a)) return false;
    if (CompareFileTime(&a.ftLastWriteTime, &g_iniTime) == 0) return false;
    g_iniTime = a.ftLastWriteTime;
    const Config n = ReadConfig(IniFile());
    Config& c = g_cfg;
    c.fpsHud = n.fpsHud;
    hud::Configure(c.fpsHud);
    // Settings that need a restart: the size, projection and hooks are fixed for the VR session.
    std::string restart;
    auto need = [&](bool changed, const char* name) {
        if (changed) restart += restart.empty() ? name : std::string(", ") + name;
    };
    need(n.pathOpenXr != c.pathOpenXr || n.openComposite != c.openComposite || n.openxrLayer != c.openxrLayer ||
             n.openxrGazeLayers != c.openxrGazeLayers,
         "[runtime]");
    need(n.wrap != c.wrap, "[proxy] wrap");
    need(n.firstCalls != c.firstCalls, "[log] first_calls");
    need(n.csvAlways != c.csvAlways, "[timing] csv_always");
    need(n.gpuTiming != c.gpuTiming, "[timing] gpu");
    need(n.benchAutoStartS != c.benchAutoStartS, "[benchmark] auto_start_s");
    need(n.expMode != c.expMode || n.expFocusSize != c.expFocusSize || n.expCenterX != c.expCenterX ||
             n.expCenterY != c.expCenterY || n.expPad != c.expPad,
         "[experiment]");
    need(n.traceCallers != c.traceCallers || n.traceDepth != c.traceDepth, "[trace]");
    need(n.quadMode != c.quadMode, "[quad] mode");
    need(n.preset != c.preset, "[quad] preset");
    need(n.peripheralMultiplier != c.peripheralMultiplier || n.focusMultiplier != c.focusMultiplier,
         "[quad] *_multiplier");
    need(n.focusSectionX != c.focusSectionX || n.focusSectionY != c.focusSectionY ||
             n.fixedSectionX != c.fixedSectionX || n.fixedSectionY != c.fixedSectionY,
         "[quad] *_section");
    need(n.probeFrames != c.probeFrames || n.probeEngine != c.probeEngine || n.probeD3D != c.probeD3D, "[quad] probe_*");
    // Where the render scales are live, mode=dlaa is a scale of 1 (ReadConfig). dlaaSr stays as the game started.
    const bool liveScales = livecfg::RenderScalesLive(c);
    need(n.dlaa != c.dlaa || (n.dlaaSr && !c.dlaaSr && !liveScales), "[dlaa] mode");
    need(n.dlaaFsrVersion != c.dlaaFsrVersion, "[dlaa] fsr_version");
    c.dlaaUpscaler = n.dlaaUpscaler;
    c.dlaaFsrSharpness = n.dlaaFsrSharpness;
    c.dlaaFsrNear = n.dlaaFsrNear;
    c.dlaaFsrFar = n.dlaaFsrFar;
    if (!liveScales) {
        need(n.dlaaRenderScale != c.dlaaRenderScale || n.dlaaOuterRenderScale != c.dlaaOuterRenderScale ||
                 n.dlaaFocusRenderScale != c.dlaaFocusRenderScale,
             "[dlaa] *render_scale");
    } else if (n.dlaa) {
        c.dlaaRenderScale = n.dlaaRenderScale;
        c.dlaaOuterRenderScale = n.dlaaOuterRenderScale;
        c.dlaaFocusRenderScale = n.dlaaFocusRenderScale;
    }
    need(n.mvr != c.mvr || n.mvrInstancing != c.mvrInstancing, "[mvr] mode");
    need(n.mvrVsPatch != c.mvrVsPatch, "[debug] mvr_vs_patch");
    need(n.mvrVsView0 != c.mvrVsView0, "[debug] mvr_vs_view0");
    need(n.mvrPsPatch != c.mvrPsPatch, "[debug] mvr_ps_patch");
    need(n.mvrGbuffer != c.mvrGbuffer, "[debug] mvr_gbuffer");
    c.dlaaPreset = n.dlaaPreset;
    c.dlaaOuterPreset = n.dlaaOuterPreset;
    c.dlaaFocusPreset = n.dlaaFocusPreset;
    c.srCbFix = n.srCbFix;  // live (sr_cb.h)
    c.dlaaJitterScaleX = n.dlaaJitterScaleX;
    c.dlaaJitterScaleY = n.dlaaJitterScaleY;
    c.dlaaMvJittered = n.dlaaMvJittered;
    c.dlaaJitter = n.dlaaJitter;
    c.dlaaMipBias = n.dlaaMipBias;
    c.dlaaMipBiasOffset = n.dlaaMipBiasOffset;
    c.dlaaSkipLocks = n.dlaaSkipLocks;
    c.dlaaBiasMask = n.dlaaBiasMask;
    c.dlaaKeyMod = n.dlaaKeyMod;
    c.dlaaKey = n.dlaaKey;
    c.dlaaExposureScale = n.dlaaExposureScale;
    c.dlaaCockpitTaa = n.dlaaCockpitTaa;
    c.dlaaDisplayPass = n.dlaaDisplayPass;
    c.dlaaOuterDisplayPass = n.dlaaOuterDisplayPass;
    c.dlaaDisplayPassMinScale = n.dlaaDisplayPassMinScale;
    c.dlaaDisplayEdge = n.dlaaDisplayEdge;
    c.windscreenDepth = n.windscreenDepth;
    c.nrMode = n.nrMode;
    c.nrKeyMod = n.nrKeyMod;
    c.nrKey = n.nrKey;
    c.nrTestKey = n.nrTestKey;
    c.nrModel = n.nrModel;
    c.nrIntensity = n.nrIntensity;
    c.nrStyle = n.nrStyle;
    c.nrPreset = n.nrPreset;
    c.nrAutoMask = n.nrAutoMask;
    c.nrUiCorrection = n.nrUiCorrection;
    c.nrLocalTone = n.nrLocalTone;
    c.nrLocalStructure = n.nrLocalStructure;
    c.nrSkinStructure = n.nrSkinStructure;
    c.nrLiveTuning = n.nrLiveTuning;
    c.panelKeyMod = n.panelKeyMod;
    c.panelKey = n.panelKey;
    c.panelWidthM = n.panelWidthM;
    c.panelDistanceM = n.panelDistanceM;
    c.panelDownM = n.panelDownM;
    c.panelTiltDeg = n.panelTiltDeg;
    c.nrDebug = n.nrDebug;
    c.nrStrength = n.nrStrength;
    c.nrOuter = n.nrOuter;
    c.nrBatch = n.nrBatch;
    c.nrOuterStep = n.nrOuterStep;
    c.nrOuterAreaPct = n.nrOuterAreaPct;
    c.nrOuterSeparate = n.nrOuterSeparate;
    c.nrInputScale = n.nrInputScale;
    c.nrTonemap = n.nrTonemap;
    c.nrTransfer = n.nrTransfer;
    c.nrMotion = n.nrMotion;
    c.nrDepth = n.nrDepth;
    c.nrDepthK = n.nrDepthK;
    need(n.nrNgx != c.nrNgx || n.nrAppId != c.nrAppId, "[nr] ngx, app_id");
    c.statsIntervalS = n.statsIntervalS;
    c.warningBox = n.warningBox;
    c.benchKeyMod = n.benchKeyMod;
    c.benchKey = n.benchKey;
    c.benchDelayS = n.benchDelayS;
    c.benchDurationS = n.benchDurationS;
    c.benchFreezePose = n.benchFreezePose;
    c.benchPoseFile = n.benchPoseFile;
    c.benchBeep = n.benchBeep;
    c.benchSequence = n.benchSequence;
    c.benchSettleS = n.benchSettleS;
    c.gazeRead = n.gazeRead;
    c.focusOffsetX = n.focusOffsetX;
    c.focusOffsetY = n.focusOffsetY;
    c.fixedOffsetX = n.fixedOffsetX;
    c.fixedOffsetY = n.fixedOffsetY;
    c.smoothen = n.smoothen;
    c.quadCenterX = n.quadCenterX;
    c.quadCenterY = n.quadCenterY;
    c.legacyEdge = n.legacyEdge;
    c.quadFeatherPx = n.quadFeatherPx;
    c.followGaze = n.followGaze;
    c.gazeHoldS = n.gazeHoldS;
    c.quadCompose = n.quadCompose;
    c.quadMarginPx = n.quadMarginPx;
    c.shotKeyMod = n.shotKeyMod;
    c.shotKey = n.shotKey;
    c.shotAutoS = n.shotAutoS;
    c.shotFull = n.shotFull;
    c.shotBenchS = n.shotBenchS;
    c.overlay = n.overlay;
    c.overlayKeyMod = n.overlayKeyMod;
    c.overlayKey = n.overlayKey;
    c.freezeKeyMod = n.freezeKeyMod;
    c.freezeKey = n.freezeKey;
    c.outerKeyMod = n.outerKeyMod;
    c.outerKey = n.outerKey;
    c.gazeKeyMod = n.gazeKeyMod;
    c.gazeKey = n.gazeKey;
    c.clones = n.clones;
    c.clonesKeyMod = n.clonesKeyMod;
    c.clonesKey = n.clonesKey;
    c.clonesViewportFix = n.clonesViewportFix;
    c.clonesBindFix = n.clonesBindFix;
    c.shotClones = n.shotClones;
    c.focusCull = n.focusCull;
    c.cullKeyMod = n.cullKeyMod;
    c.cullKey = n.cullKey;
    c.sunEffects = n.sunEffects;
    c.bonnetFromOuter = n.bonnetFromOuter;
    c.liveTrackFix = n.liveTrackFix;
    c.sunKeyMod = n.sunKeyMod;
    c.sunKey = n.sunKey;
    c.taaViews = n.taaViews;
    c.taaViewsKeyMod = n.taaViewsKeyMod;
    c.taaViewsKey = n.taaViewsKey;
    c.taaMotionFix = n.taaMotionFix;
    c.taaMotionFixKey = n.taaMotionFixKey;
    c.taskProfile = n.taskProfile;
    c.hookProfile = n.hookProfile;
    c.framegenInputs = n.framegenInputs;
    c.framegenCaptureKey = n.framegenCaptureKey;
    c.clonesMapCache = n.clonesMapCache;
    c.mvrBindSkip = n.mvrBindSkip;
    c.mvrStateTrack = n.mvrStateTrack;
    c.mvrKeyMod = n.mvrKeyMod;
    c.mvrKey = n.mvrKey;
    c.mvrJitterFix = n.mvrJitterFix;
    c.mvrModeKey = n.mvrModeKey;
    c.mvrDepthBias = n.mvrDepthBias;
    c.mvrDepthSlope = n.mvrDepthSlope;
    c.mvrDepthDilate = n.mvrDepthDilate;
    c.mvrEarly = n.mvrEarly;
    c.mvrEarlyKey = n.mvrEarlyKey;
    c.mvrMapKey = n.mvrMapKey;
    c.mvrShotCompare = n.mvrShotCompare;
    c.mvrForwardTest = n.mvrForwardTest;
    c.mvrForward = n.mvrForward;
    c.mvrForwardKey = n.mvrForwardKey;
    c.mvrForwardDepth = n.mvrForwardDepth;
    c.mvrForwardDepthKey = n.mvrForwardDepthKey;
    c.testKeyMod = n.testKeyMod;
    c.testKey = n.testKey;
    c.framegenMode = n.framegenMode;
    c.framegenBelowPercent = n.framegenBelowPercent;
    c.framegenHeadroomPercent = n.framegenHeadroomPercent;
    c.framegenFlow = n.framegenFlow;
    c.framegenHead = n.framegenHead;
    c.framegenSharp = n.framegenSharp;
    c.mvrVelocity = n.mvrVelocity;
    c.mvrVelocityKey = n.mvrVelocityKey;
    c.mvrVelocitySkip = n.mvrVelocitySkip;
    c.mvrOutlierPx = n.mvrOutlierPx;
    c.mvrOuterVelCons = n.mvrOuterVelCons;
    c.mvrVelocitySkipKey = n.mvrVelocitySkipKey;
    c.mvrGbufferPs = n.mvrGbufferPs;
    c.mvrGbufferPsKey = n.mvrGbufferPsKey;
    c.mvrDirectExtract = n.mvrDirectExtract;
    c.mvrCorner = n.mvrCorner;
    c.mvrDirectExtractKey = n.mvrDirectExtractKey;
    c.mvrNativeTargets = n.mvrNativeTargets;
    c.mvrNativeKey = n.mvrNativeKey;
    c.mvrMsColorSkip = n.mvrMsColorSkip;
    c.mvrMsColorSkipKey = n.mvrMsColorSkipKey;
    c.mvrLiveTrackSkip = n.mvrLiveTrackSkip;
    c.mvrLiveTrackSkipKey = n.mvrLiveTrackSkipKey;
    c.mvrLiveTrackEarly = n.mvrLiveTrackEarly;
    c.mvrEmptyQueue = n.mvrEmptyQueue;
    c.queueBreakdown = n.queueBreakdown;
    c.mvrVelocityRecordSkip = n.mvrVelocityRecordSkip;
    Log("Settings reloaded (live): stats_interval_s=%d | benchmark modifier=0x%X key=0x%X delay_s=%.1f duration_s=%.1f "
        "freeze_pose=%d beep=%d | gaze read=%d | quad focus_offset=(%.3f, %.3f) fixed_offset=(%.3f, %.3f) "
        "smoothen_focus_view_edges=%.3f%s follow_gaze=%d gaze_hold_s=%.2f compose=%d margin_px=%d shot_modifier=0x%X "
        "shot_key=0x%X shot_auto_s=%.1f | debug overlay=%d clones=%d clones_viewport_fix=%d clones_bind_fix=%d "
        "shot_clones=%d focus_cull=%d sun_effects=%d taa_views=%d task_profile=%d hook_profile=%d mvr_jitter_fix=%d mvr_early=%d mvr_shot_compare=%d mvr_forward_test=%d mvr_forward=%d keys 0x%X+0x%X, "
        "0x%X+0x%X, 0x%X+0x%X, 0x%X+0x%X, 0x%X+0x%X, 0x%X+0x%X, 0x%X+0x%X, 0x%X+0x%X, 0x%X+0x%X%s%s",
        c.statsIntervalS, c.benchKeyMod, c.benchKey, c.benchDelayS, c.benchDurationS, c.benchFreezePose, c.benchBeep,
        c.gazeRead, c.focusOffsetX, c.focusOffsetY, c.fixedOffsetX, c.fixedOffsetY, c.smoothen,
        c.legacyEdge ? " (pre-M7 feather_px instead)" : "", c.followGaze, c.gazeHoldS, c.quadCompose, c.quadMarginPx,
        c.shotKeyMod, c.shotKey, c.shotAutoS, c.overlay, c.clones, c.clonesViewportFix, c.clonesBindFix, c.shotClones,
        c.focusCull, c.sunEffects, c.taaViews, c.taskProfile, c.hookProfile, c.mvrJitterFix, c.mvrEarly, c.mvrShotCompare, c.mvrForwardTest, c.mvrForward, c.overlayKeyMod, c.overlayKey,
        c.freezeKeyMod, c.freezeKey, c.outerKeyMod, c.outerKey, c.gazeKeyMod, c.gazeKey, c.clonesKeyMod, c.clonesKey,
        c.cullKeyMod, c.cullKey, c.sunKeyMod, c.sunKey, c.taaViewsKeyMod, c.taaViewsKey, c.mvrKeyMod, c.mvrKey,
        restart.empty() ? "" : "; CHANGED BUT NEEDS A GAME RESTART: ", restart.c_str());
    g_iniCfg = c;
    // The game keeps what it started with; the panel turns these off and on over it and compares with the file.
    g_iniCfg.dlaa = n.dlaa;
    g_iniCfg.mvr = n.mvr;
    if (livecfg::Apply(c)) hud::Configure(c.fpsHud);  // the settings panel's values not saved yet stay
    if (g_testStep) {
        kTestScenarios[g_testStep].apply(c);
        Log("Test scenario %d of %d stays over the reloaded ini: %s", g_testStep, kTestScenarioCount - 1,
            kTestScenarios[g_testStep].name);
    }
    return true;
}

int TestScenarioStep() { return g_testStep; }
const char* TestScenarioSwitches() { return kTestScenarios[g_testStep].switches; }
int TestScenarioCount() { return kTestScenarioCount; }
const char* TestScenarioName() { return kTestScenarios[g_testStep].name; }

void TestScenarioFrame(void (*beforeChange)(int step, const char* name)) {
    const Config& c = g_cfg;
    const bool down = c.testKey && (GetAsyncKeyState(c.testKey) & 0x8000) &&
                      (!c.testKeyMod || (GetAsyncKeyState(c.testKeyMod) & 0x8000));
    const bool pressed = down && !g_testKeyDown;
    g_testKeyDown = down;
    if (!pressed) return;
    if (beforeChange) beforeChange(g_testStep, kTestScenarios[g_testStep].name);
    g_testStep = (g_testStep + 1) % kTestScenarioCount;
    RestoreTestFields(g_cfg, g_iniCfg);
    kTestScenarios[g_testStep].apply(g_cfg);
    Log("Test scenario %d of %d (hotkey): %s", g_testStep, kTestScenarioCount - 1, kTestScenarios[g_testStep].name);
    // The tester sees which one it is in the headset (the performance overlay's place, also while it is off).
    wchar_t note[128];
    swprintf_s(note, L"Test %d/%d: %hs", g_testStep, kTestScenarioCount - 1, kTestScenarios[g_testStep].name);
    hud::ShowNotice(note, 4000);
    // The tester hears which one it is ([benchmark] beep): scenario 0 one low tone, scenario n n short high ones. A tap
    // shorter than a frame is not seen (2026-11-18, ghosting run 2: the count went one ahead of the log).
    if (c.benchBeep) {
        const int n = g_testStep;
        std::thread([n] {
            if (n == 0) Beep(440, 400);
            for (int i = 0; i < n; ++i) {
                Beep(1100, 110);
                Sleep(90);
            }
        }).detach();
    }
}

const char* ExpModeName(ExpMode m) {
    switch (m) {
        case ExpMode::Focus: return "focus";
        case ExpMode::Outer: return "outer";
        default: return "off";
    }
}

const char* QuadModeName(QuadMode m) {
    switch (m) {
        case QuadMode::Probe: return "probe";
        case QuadMode::Quad: return "quad";
        default: return "off";
    }
}

void ReportGuardFault(const char* where, unsigned long code) {
    bool was = g_diagDisabled.exchange(true);
    if (!was) {
        Log("ERROR: exception 0x%08lX in diagnostic code (%s). Diagnostics disabled for the rest of the session, "
            "the game keeps running (an active [experiment] keeps its size, projection and pad).", code, where);
    }
}

}  // namespace qvfr
