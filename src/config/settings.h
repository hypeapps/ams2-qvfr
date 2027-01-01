// The player settings of qvfr.ini as the GUI shows them: percentages like QuadViews Companion, VectorXR and the LMU
// launcher (docs/architecture.md, settings GUI). Values come from the ini; the five preset keys fall back to the
// preset when they are empty, like in the proxy (common.cpp ApplyPreset).
#pragma once

#include <string>
#include <vector>

#include "ini_file.h"
#include "fps_hud_data.h"
#include "presets.h"

namespace qvfr::config {

// Hotkeys with right Ctrl (VK codes): eye tracking F1, screenshot F4, benchmark F5.
constexpr int kGazeHotkey = 0x70, kShotHotkey = 0x73, kBenchHotkey = 0x74;
using presets::kPanelWidthM;

struct Settings {
    hud::Settings fpsHud;
    int panelMod = 0xA3, panelKey = 0x71;  // [panel]: the settings in the headset, right Ctrl + F2
    float panelWidthM = kPanelWidthM;      // its width_m; live
    bool openxrLayer = true;
    bool openxr = false;          // [runtime] path
    bool quad = true;             // [quad] mode=quad (anything else: off for the GUI)
    std::string modeText = "quad";
    int preset = 1;               // index in presets::kPresets, -1 = unknown name
    std::string presetText = "balanced";
    // Effective values (given in the ini, or from the preset) and whether each was given.
    float peripheral = 0.5f, focusX = 0.35f, focusY = 0.35f, fixedX = 0.5f, fixedY = 0.45f;
    bool givenPeripheral = false, givenFocusX = false, givenFocusY = false, givenFixedX = false, givenFixedY = false;
    float focusMultiplier = 1.0f;
    float focusOffsetX = 0, focusOffsetY = 0, fixedOffsetX = 0, fixedOffsetY = 0;
    float smoothen = 0.2f;
    // The sharpening of the focus image, live. focus_sharpening_filter: lumasharpen, cas, fxaa2 or fxaa2cas.
    bool focusSharpening = false;
    std::string focusSharpeningFilter = "lumasharpen";
    float focusSharpeningStrength = 0.25f;
    bool followGaze = true;
    float gazeHoldS = 0.6f;
    int gazeKey = kGazeHotkey, gazeMod = 0xA3, benchMod = 0xA3, shotMod = 0xA3;
    bool warningBox = true;
    // [crop]: the sides of each eye the game does not render, percent 0..40 (restart); outer = the temple side.
    bool crop = false;
    int cropTop = 0, cropBottom = 0, cropOuter = 0, cropInner = 0;
    float KeptWidth() const { return crop ? (100 - cropOuter - cropInner) / 100.0f : 1.0f; }
    float KeptHeight() const { return crop ? (100 - cropTop - cropBottom) / 100.0f : 1.0f; }
    bool overlay = false;  // [debug] overlay: the gaze and the blend edges drawn in the game
    // [mvr] (docs/mvr.md): Multi-View Rendering of the focus views in outer's passes; the proxy picks the way
    bool mvr = true;                 // mode=mvr or instancing, anything but off (restart)
    // [dlaa] (docs/dlaa.md): NVIDIA DLSS or AMD FSR instead of the game's TAA
    bool dlss = false;               // mode=dlaa or dlss (restart)
    std::string upscaler = "dlss";   // dlss (NVIDIA RTX only) or fsr; live
    float fsrSharpness = 0;          // fsr_sharpness 0..1, live
    int fsrVersion = 0;              // fsr_version: 0 the newest the card has (FSR 4 or 3.1), 3 FSR 3.1 (restart)
    bool dlssUpscale = false;        // mode=dlss
    // The share of each axis the game renders, as the proxy uses it: 1 unless mode=dlss (restart).
    float dlssScale = 1.0f, dlssOuterScale = 1.0f, dlssFocusScale = 1.0f;
    // f, j, k, l, m (no key: k as the proxy; "default" reads as k, NVIDIA's DLAA default). Live. Without its key the
    // outer one is f and the focus one follows dlssPreset.
    std::string dlssPreset = "k", dlssOuterPreset = "f", dlssFocusPreset = "k";
    // [nr] (dlaa-plan D7): DLSS5 neural rendering on the finished image; runs on DLSS's motion vectors and depth, so
    // it needs DLSS on. All live. The same options as the tuning panel in the headset (proxy panel.cpp).
    bool nr = false;                 // mode=final (or the older focus)
    float nrIntensity = 1.0f, nrStrength = 1.0f, nrLocalTone = 1.0f, nrLocalStructure = 1.0f;
    int nrStyle = 0, nrPreset = 0;   // 0..3
    bool nrAutoMask = true;
    bool nrOuter = true;             // the outer views through the model too
    int nrOuterStep = 2;             // outer_resolution 1/step: 1 full, 2 half, 3 a third
    float nrOuterArea = 1.0f;        // 0.5..1
    bool nrOuterSeparate = false;    // outer_atlas=separate
    // [framegen]: a generated frame between every two of the game. Live, but for off to on.
    std::string framegen = "off";    // off, auto, 2x (the developers' repeat reads as off)
    int framegenBelow = 95;          // auto_below_percent 50..98
    bool framegenFlow = true;        // optical_flow
    // The Tweaks card. All live, liveTrackFix from the next track load.
    bool fourViews = true;           // [debug] mvr_four_views: 1 or 3 (2 and 4 only observe); runs with mvr
    bool mirrorsHalf = false;        // [quad] mirrors_every: 2 or more
    bool displaysAfterDlss = true;   // [dlaa] displays_after_dlss
    bool sunEffects = true;          // [debug] sun_effects
    bool steadyReflections = true;   // [debug] bonnet_from_outer and bonnet_one_image
    bool liveTrackFix = true;        // [debug] live_track_fix
    bool taaFix = true;              // [debug] taa_views and taa_motion_fix
    bool mipBias = true;             // [dlaa] mip_bias
    // [cpu]: render-thread core isolation via Win32 CPU Sets (live).
    bool cpuIsolateMain = false;
    // Testers
    bool csvAlways = false;
    int benchKey = 0;
    int shotKey = 0;

    bool Custom() const { return givenPeripheral || givenFocusX || givenFocusY || givenFixedX || givenFixedY; }
};

Settings Read(const IniFile& ini);

// The DLSS modes the GUI offers, with the proxy's render scale of each.
struct DlssMode {
    const char* name;
    float scale;
};
inline constexpr DlssMode kDlssModes[] = {
    {"DLAA", 1.0f}, {"Quality", 0.67f}, {"Balanced", 0.58f}, {"Performance", 0.5f}, {"Ultra performance", 0.33f}};
// The mode of a render scale, -1 for another scale (typed into the ini).
int DlssModeIndex(float scale);

// What a row of DLSS options sets: the two kinds of views in quad views, or the eye image in stereo.
enum class DlssView { Focus, Peripheral, Stereo };

// Writers: each changes the document (the caller saves). Values are written the way a person would type them.
std::string Num(float v);
void WritePreset(IniFile& ini, int preset);        // preset=<name> and the five preset keys emptied
void ClearPresetOverrides(IniFile& ini);
// DLSS on: mode=dlss when the stored scales upscale anything, else mode=dlaa. Off: mode=off and DLSS5 off, which cannot
// run without it; the scales shown until then stay stored for the next time.
void WriteDlss(IniFile& ini, bool on);
// One view's mode. The mode key follows: dlaa when nothing is upscaled any more, else dlss.
void WriteDlssScale(IniFile& ini, DlssView view, float scale);
void WriteDlssPreset(IniFile& ini, DlssView view, const std::string& preset);
// Quad views on or off. Each layout has its own DLSS modes: the one left keeps the modes shown, and the other one's
// decide between dlss and dlaa.
void WriteQuad(IniFile& ini, bool on);
// DLSS5 on ([nr] mode=final, and DLSS on when it was off; a DLSS mode already chosen stays) or off ([nr] mode=off).
void WriteNr(IniFile& ini, bool on);
// Switches of the Tweaks card that set two keys.
void WriteReflections(IniFile& ini, bool on);
void WriteTaaFix(IniFile& ini, bool on);
// A hotkey of the Debug card on (`vk`) or off (0). A tester key of the ini on the same key is turned off with it.
void WriteHotkey(IniFile& ini, const char* sec, const char* key, int vk);

// The two shortcuts the player can change: the settings in the headset ([panel]) and the performance overlay
// ([fps_hud]). Both are live.
enum class Shortcut { Panel, Overlay };
// Why the combination cannot be this shortcut (a key that does not fit, or another hotkey has it), "" when it can.
std::string ShortcutProblem(const Settings& s, Shortcut which, int modifier, int key);
// A tester key of the ini on the same key is turned off with it. The overlay's switch goes on.
void WriteShortcut(IniFile& ini, Shortcut which, int modifier, int key);

// The performance overlay's centre, whole degrees right and up from straight ahead: one of the named places when it is
// there, else position=custom. Live.
void WriteOverlayPlace(IniFile& ini, int right, int up);

// A game started with these settings changes its DLSS modes while it runs: in quad views whenever DLSS is on, with quad
// views off only when it started with upscaling.
bool LiveDlssModes(const Settings& start);

// Keys that only take effect at the next game start (the rest work while the game runs, about 1 s after saving).
struct KeyRef {
    const char* section;
    const char* key;
    const char* label;  // for the "restart needed" note
};
const std::vector<KeyRef>& RestartKeys();
// Labels of the restart keys whose values differ between two documents (empty = none).
std::vector<std::string> ChangedRestartKeys(const IniFile& before, const IniFile& now);

// The default qvfr.ini (the same text the proxy writes).
const char* DefaultIniText();

}  // namespace qvfr::config
