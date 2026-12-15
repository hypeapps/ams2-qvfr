#include "diag.h"

#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include "common.h"
#include "hooks.h"
#include "sysinfo.h"

namespace qvfr::diag {

namespace {

constexpr double kDetectedS = 20.0;  // the gaze needs a few seconds with the headset on

std::mutex g_m;
std::set<std::string> g_ids;
std::vector<std::pair<std::string, std::string>> g_facts;
std::vector<std::string> g_serious;  // texts of the serious findings, in order
size_t g_shown = 0;                  // how many of them a message box already had
int g_warnings = 0, g_notes = 0;

// The Detected block lists these keys first, in this order; any other key follows.
const char* const kOrder[] = {"Game", "Game settings", "Game TAA", "Path", "Backend", "OpenXR active runtime", "OpenXR runtime",
                              "Headset", "Gaze", "Focus window", "Quad", kMvrKey, "OpenXR layers", "OpenXR gaze layers",
                              "OpenXR mod layer", "OpenXR Toolkit", "Modules"};

// Render thread only (OnFrame), except the flag that OnShutdown also reads.
double g_firstFrameMs = -1;
uint64_t g_frames = 0, g_gazeFrames = 0, g_gazeOk = 0;
uint64_t g_src[4] = {};  // quad::SrcLive, SrcHeld, SrcFixed, SrcFrozen
const char* g_gazeSource = nullptr;
std::atomic<bool> g_detected{false};
std::atomic<bool> g_blockWritten{false};  // the Detected block is in the log: later changes go in as updates
std::string (*g_quadDescribe)() = nullptr;

std::string Percent(uint64_t part, uint64_t whole) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%.1f%%", whole ? 100.0 * (double)part / (double)whole : 0.0);
    return buf;
}

void WriteDetected(const char* when) {
    if (g_detected.exchange(true)) return;
    const Config& c = Cfg();
    const bool quadOn = c.quadMode == QuadMode::Quad;
    char buf[512];
    if (g_frames == 0) {
        Set("Gaze", "no frames yet");
    } else if (g_gazeSource) {
        snprintf(buf, sizeof(buf), "%s, valid in %s of %llu frames", g_gazeSource, Percent(g_gazeOk, g_gazeFrames).c_str(),
                 (unsigned long long)g_gazeFrames);
        Set("Gaze", buf);
    } else {
        Set("Gaze", !c.gazeRead ? "not read ([gaze] read=0)"
                                : "no source (path=openvr: SteamVR has no IVRSystem_026; path=openxr: the OpenXR layer "
                                  "is not loaded)");
    }
    const bool noGaze = g_gazeFrames == 0 || g_gazeOk * 100 < g_gazeFrames;  // valid in under 1% of the frames
    if (quadOn && c.followGaze && g_frames > 0 && noGaze)
        Report(Level::Info, "no-gaze",
               "No valid gaze in the first %.0f s: a headset without eye tracking, eye tracking off or not calibrated, or "
               "the headset not worn yet. Without a gaze the focus window stays straight ahead (FFR).",
               kDetectedS);
    const uint64_t windows = g_src[0] + g_src[1] + g_src[2] + g_src[3];
    if (windows) {
        snprintf(buf, sizeof(buf), "follows the gaze in %s of the frames, held at the last gaze %s, fixed %s, frozen %s",
                 Percent(g_src[0], windows).c_str(), Percent(g_src[1], windows).c_str(), Percent(g_src[2], windows).c_str(),
                 Percent(g_src[3], windows).c_str());
        Set("Focus window", buf);
    }
    if (!quadOn)
        Set("Quad", std::string("off ([quad] mode=") + QuadModeName(c.quadMode) + ")");
    else if (g_quadDescribe) {
        std::string q = g_quadDescribe();
        if (q.rfind("Quad: ", 0) == 0) q.erase(0, 6);
        Set("Quad", q);
    }
    if (quadOn && !c.mvr) Set(kMvrKey, "off in the settings");
    const std::string mods = sysinfo::KnownModules();
    Set("Modules", mods.empty() ? "none of the known ones" : mods);

    std::vector<std::pair<std::string, std::string>> facts;
    int warnings, notes;
    {
        std::lock_guard lock(g_m);
        for (const char* k : kOrder)
            for (const auto& f : g_facts)
                if (f.first == k) facts.push_back(f);
        for (const auto& f : g_facts) {
            bool listed = false;
            for (const char* k : kOrder) listed |= f.first == k;
            if (!listed) facts.push_back(f);
        }
        warnings = g_warnings;
        notes = g_notes;
    }
    Log("Detected (%s):", when);
    for (const auto& f : facts) Log("  %s: %s", f.first.c_str(), f.second.c_str());
    if (warnings || notes)
        Log("  Findings: %d warning(s), %d note(s); see the WARNING and Note lines", warnings, notes);
    else
        Log("  Findings: none");
    g_blockWritten = true;
    ShowPendingBox();
}

}  // namespace

void Report(Level level, const char* id, const char* fmt, ...) {
    char text[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    {
        std::lock_guard lock(g_m);
        if (!g_ids.insert(id).second) return;
        if (level == Level::Info) {
            ++g_notes;
        } else {
            ++g_warnings;
        }
        if (level == Level::Serious) g_serious.push_back(text);
    }
    Log("%s: %s", level == Level::Info ? "Note" : "WARNING", text);
}

void Set(const char* key, const std::string& value) {
    {
        std::lock_guard lock(g_m);
        bool found = false;
        for (auto& f : g_facts) {
            if (f.first != key) continue;
            found = true;
            if (f.second == value) return;
            f.second = value;
            break;
        }
        if (!found) g_facts.emplace_back(key, value);
    }
    // The settings GUI's Status page takes these over the block (DLSS usually starts after it, on the track).
    if (g_blockWritten.load()) Log("Detected update: %s: %s", key, value.c_str());
}

void ShowPendingBox() {
    std::vector<std::string> fresh;
    {
        std::lock_guard lock(g_m);
        if (g_shown >= g_serious.size()) return;
        fresh.assign(g_serious.begin() + (ptrdiff_t)g_shown, g_serious.end());
        g_shown = g_serious.size();
    }
    if (!Cfg().warningBox) {
        Log("Warning box: off ([log] warning_box=0), %zu serious finding(s) only in the log", fresh.size());
        return;
    }
    std::wstring text = L"ams2-qvfr found a problem with this game start:\n";
    for (const auto& s : fresh) text += L"\n\x2022 " + Widen(s) + L"\n";
    text += L"\nDetails: " + LogFile().wstring() +
            L"\nThe game keeps running. To stop these messages, set warning_box=0 in [log] of " + IniFile().wstring();
    Log("Warning box: shown with %zu finding(s)", fresh.size());
    // Its own thread: the game (and its VR frames) never waits for the player to click OK.
    std::thread([text] { MessageBoxW(nullptr, text.c_str(), L"ams2-qvfr", MB_OK | MB_ICONWARNING | MB_TOPMOST); }).detach();
}

void SetQuadDescribe(std::string (*describe)()) { g_quadDescribe = describe; }

void CheckStartup() {
    const Config& c = Cfg();
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const std::string name = Narrow(fs::path(exe).filename().wstring());
    if (c.quadMode == QuadMode::Quad) {
        hooks::Init();  // identifies the exe and its build and reports both
    } else {
        Set("Game", name + ", build not checked ([quad] mode=" + QuadModeName(c.quadMode) + ")");
    }
    const std::string aa = sysinfo::GameSetting("antialias"), taa = sysinfo::GameSetting("temporalantialiasenabled");
    if (aa.empty() && taa.empty()) {
        Set("Game settings", "graphicsconfigopenvrdx11.xml not found or without anti-aliasing settings");
    } else {
        Set("Game settings", "antialias=" + aa + ", temporalantialiasenabled=" + taa +
            " in graphicsconfigopenvrdx11.xml (the game's TAA itself: the Game TAA line)");
        if (taa == "1" && c.quadMode == QuadMode::Quad) {
            if (c.taaViews && !c.dlaa)  // DLSS needs TAA on
                Report(Level::Info, "taa",
                       "Temporal anti-aliasing (TAA) is on in the game. The focus views get their own TAA history and "
                       "matching TAA constants ([debug] taa_views=1); NVIDIA DLSS can replace it (RTX). MSAA remains the "
                       "most tested setting.");
            else if (!c.taaViews)
                Report(Level::Serious, "taa",
                       "Temporal anti-aliasing (TAA) is on in the game with [debug] taa_views=0: the focus area can smear "
                       "or flicker. Set taa_views=1, or turn TAA off in the game's graphics options and use MSAA.");
        }
        // The settings file can be stale or shared with the beta; the Game TAA line on the track says what the game does.
        if (taa == "0" && c.dlaa) {
            const char* upscaler = c.dlaaUpscaler == 1 ? "AMD FSR" : "NVIDIA DLSS";
            Report(Level::Serious, "dlaa-taa-settings",
                   "%s is on in the mod's settings ([dlaa] mode=%s), but the game's settings file says temporal "
                   "anti-aliasing (TAA) is off. %s replaces the game's TAA and cannot work without it. Turn TAA on (and "
                   "MSAA off) in the game's graphics options, or turn DLSS/FSR off in the mod's settings.",
                   upscaler, c.dlaaSr ? "dlss" : "dlaa", upscaler);
        }
    }
    ShowPendingBox();
}

void NoteOpenVrSystem(vr::IVRSystem* real) {
    if (!real) return;
    auto prop = [&](vr::ETrackedDeviceProperty p) {
        char buf[256] = {};
        vr::TrackedPropertyError e = vr::TrackedProp_Success;
        real->GetStringTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, p, buf, sizeof(buf), &e);
        return e == vr::TrackedProp_Success ? std::string(buf) : std::string("?");
    };
    // Prop_TrackingSystemName_String is whatever the driver reports: CustomHeadsetOpenVR keeps Pimax's "aapvr" for
    // Pimax headsets. Prop_ActualTrackingSystemName_String (1054, not in the 0.9.12 header) is set by SteamVR to the
    // name of the driver that is loaded; older runtimes do not have it.
    constexpr auto kActualTrackingSystemName = (vr::ETrackedDeviceProperty)1054;
    const std::string trackingSystem = prop(vr::Prop_TrackingSystemName_String);
    const std::string actual = prop(kActualTrackingSystemName);
    const std::string driver = actual != "?" && !actual.empty() ? actual : trackingSystem;
    std::string driverNote = "SteamVR driver \"" + driver + "\"";
    if (driver != trackingSystem) driverNote += ", tracking system \"" + trackingSystem + "\"";
    Set("Headset", "\"" + prop(vr::Prop_ModelNumber_String) + "\" by \"" + prop(vr::Prop_ManufacturerName_String) +
                       "\" (" + driverNote + ")");

    // Pimax's own SteamVR driver gives a wrong gaze to OpenVR apps: GetEyeTrackedFoveationCenter lands far outside the
    // image (its gaze origin is not head-relative and its forward is +Z; checked 2026-11-03, Dream Air). Its OpenXR gaze
    // is usable. Not for headsets that say they have no eye tracking (Prop_SupportsXrEyeGazeInteraction_Bool, 2.x id).
    const Config& c = Cfg();
    if (driver == "aapvr" && c.quadMode == QuadMode::Quad && c.followGaze && c.gazeRead) {
        constexpr auto kSupportsXrEyeGaze = (vr::ETrackedDeviceProperty)6009;
        vr::TrackedPropertyError e = vr::TrackedProp_Success;
        const bool eye = real->GetBoolTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, kSupportsXrEyeGaze, &e);
        if (eye || e != vr::TrackedProp_Success)
            Report(Level::Serious, "pimax-openvr-gaze",
                   "Eye tracking does not work with Pimax's SteamVR driver on the OpenVR path: it gives the game a wrong "
                   "gaze, so the sharp area does not follow your eyes. Set the VR API to OpenXR in the mod's settings "
                   "(path=openxr in [runtime]) or use the CustomHeadsetOpenVR driver. To drop eye tracking instead, turn "
                   "it off in the settings (follow_gaze=0).");
    }
}

void CheckModule(const std::wstring& fileNameLower) {
    if (fileNameLower.find(L"libmagic") != std::wstring::npos)
        Report(Level::Serious, "libmagic",
               "Pimax LibMagic (%s, Foveated rendering in Pimax Play) is loaded into the game. It does not work with AMS2 "
               "and can break the mod's image: turn off Foveated rendering in Pimax Play.",
               Narrow(fileNameLower).c_str());
}

void OnFrame(const char* gazeSource, bool gazeOk, int windowSrc) {
    if (g_detected.load(std::memory_order_relaxed)) return;
    const double now = NowMs();
    if (g_firstFrameMs < 0) g_firstFrameMs = now;
    ++g_frames;
    if (gazeSource) {
        g_gazeSource = gazeSource;
        ++g_gazeFrames;
        g_gazeOk += gazeOk;
    }
    if (windowSrc >= 0 && windowSrc < 4) ++g_src[windowSrc];
    if (now - g_firstFrameMs >= kDetectedS * 1000) {
        char when[64];
        snprintf(when, sizeof(when), "%.0f s after the first frame", kDetectedS);
        WriteDetected(when);
    }
}

void OnShutdown() {
    char when[96];
    if (g_firstFrameMs < 0)
        snprintf(when, sizeof(when), "at VR_Shutdown, no frames");
    else
        snprintf(when, sizeof(when), "at VR_Shutdown, %.0f s after the first frame", (NowMs() - g_firstFrameMs) / 1000);
    WriteDetected(when);
}

}  // namespace qvfr::diag
