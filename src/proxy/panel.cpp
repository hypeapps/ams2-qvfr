// The settings panel in the headset: see panel.h.
#include "panel.h"

#include <windows.h>

#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "common.h"
#include "ini_config.h"
#include "dlaa.h"
#include "fps_hud.h"
#include "framegen.h"
#include "framegen_vr.h"
#include "frame.h"
#include "gpu.h"
#include "ini_file.h"
#include "live_cfg.h"
#include "nr.h"
#include "panel_input.h"
#include "panel_ui.h"
#include "perf.h"
#include "presets.h"
#include "quad.h"
#include "runtime.h"
#include "shortcut_keys.h"
#include "sysinfo.h"
#include "wrappers.h"
#include "xr_layer.h"

namespace qvfr::panel {

namespace {

// The texture in px (about 25 px per degree at the default place); the overlay shows its top down to the picture's
// height (panelui::Ui::ContentHeight), so the panel is as tall as the open tab needs.
constexpr unsigned kW = 1500, kH = 1400;
constexpr char kOverlayKey[] = "ams2qvfr.settings";
constexpr float kMouseScale = 1.0f;  // texture px per mouse count
constexpr float kWheelPx = 84;       // the rows scroll by about one a notch
constexpr float kMaxMoveM = 0.7f;    // a dragged panel stays within reach: m from straight ahead, to each side

using K = nr::Knob;
using L = livecfg::Key;
using R = panelui::Row;
using V = panelui::View;

enum class Tab { Rendering, EyeTracking, Sharpening, Dlss5, Framegen, Tweaks, Hud, Count };
const char* const kTabNames[] = {"Rendering", "Eye tracking", "Sharpening", "DLSS5", "Frame generation", "Tweaks", "Overlays"};

// Where a row's value lives: a DLSS5 knob (nr.h), a session value over the ini (live_cfg.h), a quad switch (quad.h),
// DLSS5 on the final images, the performance overlay shown now, DLSS or FSR instead of the game's TAA, or which of the
// two runs (dlaa.h).
enum class Src { Knob, Live, Switch, NrOn, HudShow, DlssOn, Upscaler };

// When a row shows (quad views or stereo, DLSS or FSR, the sharpening on) and when it is in effect (else dimmed).
enum Need : unsigned {
    QuadOnly = 1, StereoOnly = 2, DlssOnly = 512, FsrOnly = 1024, SharpeningOnly = 8192,  // shown
    NeedDlss = 4, NeedSr = 8, NeedNrOuter = 16, NeedQuad = 32, NeedMvr = 64, NeedNrFiles = 128,  // in effect
    NeedBoth = 256,  // both upscalers can run
    NeedFgPath = 2048, NeedFramegen = 4096  // OpenVR, or OpenXR with the mod's layer; frame generation on
};

const char* const kDlssPresets[] = {"F", "J", "K", "L", "M"};
const int kDlssPresetValues[] = {6, 10, 11, 12, 13};
// DLSS's modes as the settings app's tiles: name and render scale; the tile's bar is the share of pixels (scale squared).
const char* const kScales[] = {"DLAA", "Quality", "Balanced", "Performance", "Ultra performance"};
const int kScaleValues[] = {100, 67, 58, 50, 33};
const char* const kUpscalers[] = {"NVIDIA DLSS", "AMD FSR"};
const char* const kFramegenModes[] = {"Off", "Automatic", "2x"};
const char* const kSharpeningFilters[] = {"LumaSharpen", "CAS", "FXAA2", "FXAA2 CAS"};
const char* const kLayouts[] = {"Full", "Minimal"};
const int kLayoutValues[] = {1, 0};
const char* const kPositions[] = {"Bottom", "Top", "Left", "Right"};
const char* const kStyles[] = {"Default", "1", "Cinematic", "3"};
const char* const kNrPresets[] = {"Default", "#1", "#2", "#3"};
const char* const kOuterRes[] = {"Full", "1/2", "1/3"};
const char* const kEvaluation[] = {"With the focus", "Separate"};

// One row: a heading, a value (left/right steps it, its bar takes a click), a toggle or a choice of options.
struct Item {
    Tab tab;
    R::Kind kind;
    const char* label;
    const char* hint = nullptr;
    Src src = Src::Knob;
    K knob = K::Count;
    L live = L::Count;
    const char* sw = nullptr;
    unsigned need = 0;
    int min = 0, max = 1, step = 1;
    const char* const* names = nullptr;  // Choice: the options
    const int* values = nullptr;         // Choice: each option's value (null: min, min + 1, ...)
    int count = 0;                       // Choice: the options' number
    const char* fmt = nullptr;           // Value: printf of value / div
    float div = 1;
    const char* desc = nullptr;          // after the label, on its line
    const char* optLabel = nullptr;      // Choice: before the options
    bool tiles = false;                  // Choice: DLSS's mode tiles (kScales), without the label line
    bool gazeKey = false;                // [debug] gaze_key after the hint, as keycaps
    const char* logName = nullptr;       // in the log instead of the label (a label that needs its heading)
};

template <size_t N>
constexpr int Count(const char* const (&)[N]) {
    return (int)N;
}

Item Head(Tab t, const char* label) { return {t, R::Head, label}; }
Item KnobItem(Tab t, R::Kind kind, const char* label, const char* hint, K k, int min = 0, int max = 1, int step = 1) {
    Item it{t, kind, label, hint, Src::Knob, k};
    it.min = min;
    it.max = max;
    it.step = step;
    return it;
}
Item LiveItem(Tab t, R::Kind kind, const char* label, const char* hint, L k, unsigned need = 0) {
    Item it{t, kind, label, hint, Src::Live};
    it.live = k;
    it.need = need;
    return it;
}
template <size_t N>
Item WithOptions(Item it, const char* const (&names)[N], const int* values = nullptr) {
    it.names = names;
    it.count = (int)N;
    it.values = values;
    if (!values) it.max = it.min + (int)N - 1;
    return it;
}
Item WithRange(Item it, int min, int max, int step, const char* fmt, float div) {
    it.min = min;
    it.max = max;
    it.step = step;
    it.fmt = fmt;
    it.div = div;
    return it;
}
Item Needs(Item it, unsigned need) {
    it.need |= need;
    return it;
}
Item Logged(Item it, const char* name) {
    it.logName = name;
    return it;
}
// A DLSS view as the settings app shows it: the name, what it is and the preset, then the mode tiles.
Item PresetItem(Tab t, const char* label, const char* desc, L k, unsigned need) {
    Item it = WithOptions(LiveItem(t, R::Choice, label, nullptr, k, need | NeedDlss | DlssOnly), kDlssPresets,
                          kDlssPresetValues);
    it.desc = desc;
    it.optLabel = "Preset";
    return it;
}
Item ModeItem(Tab t, const char* label, L k, unsigned need) {
    Item it = WithOptions(LiveItem(t, R::Choice, label, nullptr, k, need | NeedDlss | NeedSr), kScales, kScaleValues);
    it.tiles = true;
    return it;
}

std::vector<Item> MakeItems() {
    std::vector<Item> v;
    const Tab rn = Tab::Rendering, et = Tab::EyeTracking, sh = Tab::Sharpening, nr = Tab::Dlss5, fg = Tab::Framegen,
              tw = Tab::Tweaks, hu = Tab::Hud;
    // The tab names the group, so a tab has no heading of its own; headings mark the groups inside it.

    // Rendering, as the settings app's card: MVR, DLSS and DLSS5, then DLSS's preset and mode per kind of view
    // (quad views) or for both eyes (stereo).
    {
        Item it{rn, R::Toggle, "Multi-View Rendering (MVR)",
                "The outer view draws the scene of its sharp area in the same pass. Saves CPU time every frame. Turns "
                "back on only in a game started with it",
                Src::Switch};
        it.sw = "mvr";
        it.need = QuadOnly | NeedMvr;
        v.push_back(it);
    }
    v.push_back(Needs({rn, R::Toggle, "DLSS or FSR",
                       "Replaces the game's TAA. Turns back on only in a game started with it", Src::DlssOn},
                      NeedDlss));
    v.push_back(Needs(WithOptions({rn, R::Choice, "Upscaler", "FSR has the same modes as DLSS, without the presets",
                                   Src::Upscaler},
                                  kUpscalers),
                      NeedDlss | NeedBoth));
    v.push_back(Needs(WithRange(LiveItem(rn, R::Value, "FSR sharpening", "On top of the game's own sharpening. 0 is off",
                                         L::FsrSharpness),
                                0, 100, 5, "%.0f%%", 1),
                      NeedDlss | FsrOnly));
    v.push_back(Needs({rn, R::Toggle, "NVIDIA DLSS5",
                       "NVIDIA's model reworks the light and materials of the image. Turns DLSS on", Src::NrOn},
                      NeedDlss | NeedNrFiles | DlssOnly));
    v.push_back(Needs(Head(rn, "Presets and modes"), DlssOnly));
    v.push_back(PresetItem(rn, "Focus", "The sharp area you look at", L::FocusPreset, QuadOnly));
    v.push_back(Needs(Head(rn, "Focus"), QuadOnly | FsrOnly));  // the preset rows name the views with DLSS
    v.push_back(ModeItem(rn, "Focus mode", L::FocusRenderScale, QuadOnly));
    v.push_back(PresetItem(rn, "Periphery", "The whole field of view", L::OuterPreset, QuadOnly));
    v.push_back(Needs(Head(rn, "Periphery"), QuadOnly | FsrOnly));
    v.push_back(ModeItem(rn, "Periphery mode", L::OuterRenderScale, QuadOnly));
    v.push_back(PresetItem(rn, "Image", "The image of each eye", L::Preset, StereoOnly));
    v.push_back(Needs(Head(rn, "Image"), StereoOnly | FsrOnly));
    v.push_back(ModeItem(rn, "Mode", L::RenderScale, StereoOnly));
    v.push_back(LiveItem(sh, R::Toggle, "Sharpening",
                         "It only applies to the focus image and replaces the game's active sharpening (or FSR sharpening).",
                         L::FocusSharpening, QuadOnly | NeedQuad));
    v.push_back(Logged(WithOptions(LiveItem(sh, R::Choice, "Filter", "FXAA2 also smooths edges and is softer",
                                            L::FocusSharpeningFilter, QuadOnly | SharpeningOnly | NeedQuad),
                                   kSharpeningFilters),
                       "Sharpening filter"));
    v.push_back(Logged(WithRange(LiveItem(sh, R::Value, "Strength", nullptr,
                                          L::FocusSharpeningStrength, QuadOnly | SharpeningOnly | NeedQuad),
                                 0, 100, 5, "%.0f%%", 1),
                       "Sharpening strength"));

    // Eye tracking and the focus area.
    {
        Item it{et, R::Toggle, "Eye tracking", "Off: the sharp area stays straight ahead.", Src::Switch};
        it.sw = "follow_gaze";
        it.need = NeedQuad;
        it.gazeKey = true;
        v.push_back(it);
        it.label = "Show the gaze";
        it.hint = "A white ring where you look. Red where the focus starts to blend in, green where it is sharp";
        it.sw = "gaze_overlay";
        it.gazeKey = false;
        v.push_back(it);
    }
    v.push_back(WithRange(LiveItem(et, R::Value, "Hold the last gaze",
                                   "How long the sharp area waits when the eye tracker loses your eyes", L::GazeHold,
                                   NeedQuad),
                          0, 20, 1, "%.1f s", 10));
    v.push_back(Head(et, "Focus shift with eye tracking"));
    v.push_back(Logged(WithRange(LiveItem(et, R::Value, "Horizontal", "+ moves both areas away from the nose",
                                          L::FocusOffsetX, NeedQuad),
                                 -50, 50, 1, "%+.0f%%", 1),
                       "Horizontal shift"));
    v.push_back(Logged(WithRange(LiveItem(et, R::Value, "Vertical", "+ moves both areas up", L::FocusOffsetY, NeedQuad),
                                 -50, 50, 1, "%+.0f%%", 1),
                       "Vertical shift"));
    v.push_back(Head(et, "Focus shift without eye tracking"));
    v.push_back(Logged(WithRange(LiveItem(et, R::Value, "Horizontal", nullptr, L::FixedOffsetX, NeedQuad), -50, 50, 1,
                                 "%+.0f%%", 1),
                       "Horizontal shift without eye tracking"));
    v.push_back(Logged(WithRange(LiveItem(et, R::Value, "Vertical", nullptr, L::FixedOffsetY, NeedQuad), -50, 50, 1,
                                 "%+.0f%%", 1),
                       "Vertical shift without eye tracking"));
    v.push_back(Head(et, "Focus edge"));
    {
        Item it = KnobItem(et, R::Value, "Transition thickness", "Width of the blend between the focus and the periphery",
                           K::Smoothen);
        it = WithRange(it, 0, 50, 1, "%.2f", 100);  // the ini's range 0..0.5
        it.need = NeedQuad;
        v.push_back(it);
    }

    // DLSS5: the options in the order and with the names of DXL and nr-bridge, then the mod's own. Not here (the ini's
    // value stays): UI correction, the edit map ([nr] debug) and skin structure (no skin in AMS2's cockpit).
    v.push_back(Needs({nr, R::Toggle, "DLSS5", "Turns DLSS5 off and on again to compare", Src::NrOn}, NeedDlss));
    v.push_back(Needs(WithRange(KnobItem(nr, R::Value, "Intensity", "How much of the model's change reaches the image",
                                         K::Intensity),
                                0, 100, 5, "%.2f", 100),
                      NeedDlss));
    v.push_back(Needs(WithOptions(KnobItem(nr, R::Choice, "Style", "The model's look. Cinematic: softer, photographic light",
                                           K::Style),
                                  kStyles),
                      NeedDlss));
    v.push_back(Needs(WithOptions(KnobItem(nr, R::Choice, "Preset", "The model's variant. #1 costs about twice the GPU time",
                                           K::Preset),
                                  kNrPresets),
                      NeedDlss));
    v.push_back(Needs(WithRange(KnobItem(nr, R::Value, "Strength", "Multiplies the model's change; above 1 stronger",
                                         K::Strength),
                                0, 300, 10, "%.1fx", 100),
                      NeedDlss));
    v.push_back(Needs(WithRange(KnobItem(nr, R::Value, "Local tone", "Light and shadow in small areas (local contrast)",
                                         K::LocalTone),
                                0, 200, 10, "%.2f", 100),
                      NeedDlss));
    v.push_back(Needs(WithRange(KnobItem(nr, R::Value, "Local structure", "Fine detail and texture of surfaces",
                                         K::LocalStructure),
                                0, 200, 10, "%.2f", 100),
                      NeedDlss));
    v.push_back(Needs(KnobItem(nr, R::Toggle, "Auto mask", "Leaves flat text and displays as they are", K::AutoMask),
                      NeedDlss));
    v.push_back(Head(nr, "Periphery"));
    v.push_back(Logged(Needs(KnobItem(nr, R::Toggle, "DLSS5 on the periphery",
                                      "The periphery too; hides the tone step at the focus edge, about +0.5 ms", K::Outer),
                             NeedDlss),
                       "DLSS5 on the periphery"));
    {
        Item it = KnobItem(nr, R::Choice, "Resolution", "Lower is cheaper; only the model's change is enlarged back",
                           K::OuterRes, 1);
        v.push_back(Logged(Needs(WithOptions(it, kOuterRes), NeedDlss | NeedNrOuter), "Periphery resolution"));
    }
    v.push_back(Logged(Needs(WithRange(KnobItem(nr, R::Value, "Area",
                                                "Only this centre part of the periphery goes through the model",
                                                K::OuterArea),
                                       50, 100, 5, "%.0f%%", 1),
                             NeedDlss | NeedNrOuter),
                       "Periphery area"));
    v.push_back(Logged(Needs(WithOptions(KnobItem(nr, R::Choice, "Evaluation",
                                                  "Separate: the periphery does not change the focus, about +0.9 ms",
                                                  K::OuterSeparate),
                                         kEvaluation),
                             NeedDlss | NeedNrOuter),
                       "Periphery evaluation"));

    // Frame generation.
    v.push_back(Logged(Needs(WithOptions(LiveItem(fg, R::Choice, "Generated frames",
                                                  "A picture of the mod's own between two frames of the game. Automatic: "
                                                  "only while the game cannot hold the refresh rate. Needs TAA, and a game "
                                                  "restart when it was off at the start",
                                                  L::FramegenMode),
                                         kFramegenModes),
                             NeedFgPath | NeedQuad),
                       "Frame generation"));
    v.push_back(Logged(Needs(WithRange(LiveItem(fg, R::Value, "Automatic: turn on below",
                                                "Share of the headset's refresh rate the game has to fall under",
                                                L::FramegenBelow),
                                       50, 98, 1, "%.0f%%", 1),
                             NeedFgPath | NeedQuad | NeedFramegen),
                       "Frame generation, automatic below"));
    v.push_back(Logged(Needs(LiveItem(fg, R::Toggle, "NVIDIA optical flow",
                                      "Finds the motion of fences and windscreen stickers, which the game gives none for. "
                                      "NVIDIA RTX only",
                                      L::FramegenFlow),
                             NeedFgPath | NeedQuad | NeedFramegen),
                       "Frame generation's optical flow"));

    // Live tweaks (settings that take effect on the fly while driving; live_track_fix waits for the next track load).
    v.push_back(Needs(Head(tw, "Performance"), QuadOnly));
    v.push_back(LiveItem(tw, R::Toggle, "Single-pass stereo",
                         "Draws both eyes at once to lower CPU load. Needs MVR", L::FourViews,
                         QuadOnly | NeedQuad | NeedMvr));
    v.push_back(LiveItem(tw, R::Toggle, "Half-rate mirrors",
                         "Updates the car's mirrors every second frame to lower CPU and GPU load", L::MirrorsHalf,
                         QuadOnly | NeedQuad));
    v.push_back(Head(tw, "Image fixes"));
    v.push_back(LiveItem(tw, R::Toggle, "Display ghosting fix",
                         "Removes DLSS and FSR ghosting on dashboard displays and mirrors", L::DisplaysAfterDlss,
                         NeedDlss));
    v.push_back(LiveItem(tw, R::Toggle, "Sun glare fix",
                         "Removes the box around the focus when you look towards the sun", L::SunEffects,
                         QuadOnly | NeedQuad));
    v.push_back(LiveItem(tw, R::Toggle, "Reflection fix",
                         "Stops reflections on your car from moving with your gaze", L::Reflections,
                         QuadOnly | NeedQuad));
    v.push_back(LiveItem(tw, R::Toggle, "Focus smearing fix",
                         "Removes smearing in the focus with TAA, DLSS or FSR", L::TaaFix,
                         QuadOnly | NeedQuad));
    v.push_back(LiveItem(tw, R::Toggle, "Sharper textures",
                         "Makes textures sharper with DLSS or FSR", L::MipBias, NeedDlss));
    // The performance overlay and this panel, as the settings app's Overlays page.
    v.push_back(Head(hu, "Performance overlay"));
    v.push_back({hu, R::Toggle, "Show", nullptr, Src::HudShow});
    v.push_back(WithOptions(LiveItem(hu, R::Choice, "Layout", nullptr, L::HudDetails), kLayouts, kLayoutValues));
    v.push_back(WithOptions(LiveItem(hu, R::Choice, "Position", nullptr, L::HudPosition), kPositions));
    v.push_back(Logged(WithRange(LiveItem(hu, R::Value, "Horizontal", nullptr, L::HudHorizontal),
                                 -(int)hud::kMaxHorizontalDeg, (int)hud::kMaxHorizontalDeg, 1, "%.0f", 1),
                       "Performance overlay, horizontal"));
    v.push_back(Logged(WithRange(LiveItem(hu, R::Value, "Vertical", nullptr, L::HudVertical),
                                 -(int)hud::kMaxVerticalDeg, (int)hud::kMaxVerticalDeg, 1, "%.0f", 1),
                       "Performance overlay, vertical"));
    v.push_back(Logged(WithRange(LiveItem(hu, R::Value, "Distance", nullptr, L::HudDistance), 30, 150, 1, "%.2f m", 100),
                       "Performance overlay, distance"));
    v.push_back(Logged(WithRange(LiveItem(hu, R::Value, "Size", nullptr, L::HudScale), 50, 200, 5, "%.0f%%", 1),
                       "Performance overlay, size"));
    v.push_back(LiveItem(hu, R::Toggle, "Fade when not looking",
                         "With eye tracking, the overlay fades to 10% while you look elsewhere and comes back when you "
                         "look at it. Without a gaze it stays fully visible.",
                         L::HudGazeFade));
    v.push_back(Head(hu, "Settings panel (this panel)"));
    v.push_back(Logged(WithRange(LiveItem(hu, R::Value, "Size", nullptr, L::PanelSize), presets::kPanelSizeMin,
                                 presets::kPanelSizeMax, 5, "%.0f%%", 1),
                       "Panel size"));
    return v;
}

const std::vector<Item>& Items() {
    static const std::vector<Item> items = MakeItems();
    return items;
}

struct State {
    panelui::Ui ui;
    bool open = false;
    bool failed = false;   // no picture or no overlay: off for the session
    bool faulted = false;  // an exception: off for the session
    bool hotkeyDown = false;
    Tab tab = Tab::Rendering;
    int sel = -1;  // index into the open tab's rows
    V::Zone zone = V::Rows;
    int action = 0;
    uint32_t gen = 0;
    vr::VROverlayHandle_t handle = vr::k_ulOverlayHandleInvalid;
    bool created = false, shown = false;
    float placed[6] = {-1, -1, -1, -1, -1, -1};  // width, distance, down, tilt, right and the picture's height last set
    unsigned boundsH = 0;                    // the picture's height in the texture bounds last set
    int held = 0;                        // the key held for repeats
    double next = 0;                     // its next repeat (ms)
    std::string status;                  // the result of Save, shown until statusUntil (ms)
    double statusUntil = 0;
    // The mouse: the cursor in px of the picture, shown after the first move; the left button; a bar being dragged.
    float cx = kW / 2.0f, cy = kH / 2.0f;
    bool cursor = false;
    bool left = false;
    int dragRow = -1;
    bool dragScroll = false;  // the scroll bar
    // The panel dragged by its top bar: how far from the ini's place (m), until the game ends.
    bool dragPanel = false;
    float movedRight = 0, movedDown = 0;
    // The game runs without TAA (MSAA, or no anti-aliasing): DLSS and FSR, which replace it, cannot run.
    bool noTaa = false;
    uint64_t resolves = 0;    // the game's TAA resolves at the last look
    double resolvesAt = 0;    // when they last grew (ms)
    // The measured values of the DLSS5 tab, once a second from the running totals (frame.h, nr.h).
    double statsAt = 0;  // 0: take a new baseline
    frame::Totals frames;
    nr::Totals nr;
    std::vector<panelui::Stat> stats, details;
    std::string statsBig, statsNote;  // NR's cost (the large figure), why it is not measured
};
State& g = *new State;  // never destroyed: no D3D11 or RmlUi calls at the DLL's unload

template <class F>
void Protect(const char* where, F&& f) {
    if (g.faulted) return;
    unsigned long code = 0;
    __try {
        f();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        g.faulted = true;
        Log("ERROR: exception 0x%08lX in the settings panel (%s); the panel is off for the session", code, where);
    }
}

bool Pressed(int mod, int key, bool& wasDown) {
    const bool down = key && (GetAsyncKeyState(key) & 0x8000) && (!mod || (GetAsyncKeyState(mod) & 0x8000));
    const bool edge = down && !wasDown;
    wasDown = down;
    return edge;
}

std::string Fmt(const char* f, double v) {
    char b[64];
    snprintf(b, sizeof(b), f, v);
    return b;
}

// ---------------------------------------------------------------- what shows

// A heading: not selected, no value.
bool Passive(const Item& it) { return it.kind == R::Head; }

bool QuadSession() { return Cfg().quadMode == QuadMode::Quad; }

// FSR is the upscaler: its rows show in place of the DLSS presets and DLSS5, which run with NVIDIA DLSS only.
bool Fsr() { return dlaa::GetUpscalerSwitch() == 1; }

std::vector<Tab> Tabs() {
    std::vector<Tab> t = {Tab::Rendering, Tab::EyeTracking};
    if (QuadSession()) t.push_back(Tab::Sharpening);
    if ((Cfg().nrMode || nr::FinalOn()) && !Fsr() && !g.noTaa) t.push_back(Tab::Dlss5);
    if (QuadSession()) t.push_back(Tab::Framegen);
    if (QuadSession() || !g.noTaa) t.push_back(Tab::Tweaks);
    t.push_back(Tab::Hud);
    return t;
}

bool Shown(const Item& it) {
    if (it.tab != g.tab) return false;
    if ((it.need & QuadOnly) && !QuadSession()) return false;
    if ((it.need & StereoOnly) && QuadSession()) return false;
    if ((it.need & (Fsr() ? DlssOnly : FsrOnly)) != 0) return false;
    if (g.noTaa && (it.need & (NeedDlss | DlssOnly | FsrOnly))) return false;
    if ((it.need & SharpeningOnly) && !Cfg().focusSharpening) return false;
    return true;
}

// The open tab's rows.
std::vector<const Item*> Rows() {
    std::vector<const Item*> rows;
    for (const Item& it : Items())
        if (Shown(it)) rows.push_back(&it);
    return rows;
}

// NVIDIA's DLSS5 model and the mod's forwarder in x64\qvfr (the user downloads the model), checked once.
bool NrFiles() {
    static const bool ok = [] {
        std::error_code ec;
        const fs::path dir = ModuleDir() / L"qvfr";
        return fs::exists(dir / L"nvngx_dlssnr.dll", ec) && fs::exists(dir / L"nvngx.dll_qvfr_nr.dll", ec);
    }();
    return ok;
}

// The row does not change anything in this session (dimmed; its hint says why). NeedNrOuter rows still change.
bool Unavailable(const Item& it) {
    const Config& c = Cfg();
    return ((it.need & NeedDlss) && !c.dlaa) || ((it.need & NeedSr) && !RenderScalesLive(c)) ||
           ((it.need & NeedQuad) && !quad::GetInfo().on) || ((it.need & NeedMvr) && !quad::GetInfo().mvrInstalled) ||
           ((it.need & NeedNrFiles) && !NrFiles()) || ((it.need & NeedBoth) && !dlaa::UpscalerChoice()) ||
           ((it.need & NeedFgPath) && runtime::OpenXrPath() && !xrlayer::Loaded());
}

// Some view renders below its size at the scales chosen now.
bool Upscales() {
    const Config& c = Cfg();
    return QuadSession() ? qvfr::Upscales(c.dlaaOuterRenderScale, c.dlaaFocusRenderScale)
                         : qvfr::Upscales(c.dlaaRenderScale, c.dlaaRenderScale);
}

// DLSS runs now: on in this game and not switched to the game's TAA (the panel's switch or the [dlaa] key).
bool DlssRuns() { return Cfg().dlaa && dlaa::GetGameTaaSwitch() == 0; }

bool InEffect(const Item& it) {
    const Config& c = Cfg();
    if (Unavailable(it)) return false;
    // DLSS's options wait while the game's TAA runs; the DLSS5 switch turns DLSS on with it.
    if ((it.need & NeedDlss) && it.src != Src::DlssOn && it.src != Src::NrOn && !DlssRuns()) return false;
    if ((it.need & NeedNrOuter) && nr::GetKnob(K::Outer) == 0) return false;
    if ((it.need & NeedFramegen) && !c.FramegenWarps()) return false;
    return true;
}

// ---------------------------------------------------------------- values

int SwitchValue(const char* name) {
    int v = 0;
    quad::GetSwitch(name, v);
    return v;
}

// The quad switches the panel shows: their key in qvfr.ini, its values for on and off, and the setting it gives.
struct SwitchIni {
    const char *name, *section, *key, *on, *off;
    bool Config::* field;
};
const SwitchIni kSwitchIni[] = {{"follow_gaze", "quad", "follow_gaze", "1", "0", &Config::followGaze},
                                {"gaze_overlay", "debug", "overlay", "1", "0", &Config::overlay},
                                {"mvr", "mvr", "mode", "mvr", "off", &Config::mvr}};

const SwitchIni* SwitchOf(const char* name) {
    for (const SwitchIni& s : kSwitchIni)
        if (!strcmp(s.name, name)) return &s;
    return nullptr;
}

int IniSwitch(const char* name) {
    const SwitchIni* s = SwitchOf(name);
    return s && IniCfg().*(s->field) ? 1 : 0;
}

// DLSS5 on in qvfr.ini.
bool NrIni() { return IniCfg().nrMode != 0; }

int ValueOf(const Item& it) {
    switch (it.src) {
        case Src::Knob: return nr::GetKnob(it.knob);
        case Src::Live:
            // Where the overlay is, also at a named place, whose angles are not the ini's.
            if (it.live == L::HudHorizontal) return (int)std::lround(hud::AnglesOf(Cfg().fpsHud).right);
            if (it.live == L::HudVertical) return (int)std::lround(hud::AnglesOf(Cfg().fpsHud).up);
            return livecfg::Get(it.live);
        case Src::Switch: return SwitchValue(it.sw);
        case Src::NrOn: return nr::FinalOn() ? 1 : 0;
        case Src::HudShow: return hud::Current().enabled ? 1 : 0;
        case Src::DlssOn: return DlssRuns() ? 1 : 0;
        case Src::Upscaler: return dlaa::GetUpscalerSwitch();
    }
    return 0;
}

// Set over the ini in this session (a mark after the label; Save writes it).
bool Changed(const Item& it) {
    switch (it.src) {
        case Src::Knob: return nr::KnobSet(it.knob);
        case Src::Live: return livecfg::IsSet(it.live);
        case Src::Switch: return SwitchValue(it.sw) != IniSwitch(it.sw);
        case Src::HudShow: return hud::Current().enabled != IniCfg().fpsHud.enabled;
        case Src::NrOn: return nr::FinalOn() != NrIni();
        case Src::DlssOn: return DlssRuns() != IniCfg().dlaa;
        case Src::Upscaler: return Cfg().dlaa && dlaa::GetUpscalerSwitch() != IniCfg().dlaaUpscaler;
    }
    return false;
}

void SetValue(const Item& it, int v) {
    switch (it.src) {
        case Src::Knob:
            nr::ClearKnob(it.knob);  // back at the ini's value: nothing over the ini
            if (nr::GetKnob(it.knob) != v) nr::SetKnob(it.knob, v);
            break;
        case Src::Live: {
            const hud::Angles at = hud::AnglesOf(Cfg().fpsHud);
            if (it.live == L::HudHorizontal)
                livecfg::PlaceHud(v, (int)std::lround(at.up));
            else if (it.live == L::HudVertical)
                livecfg::PlaceHud((int)std::lround(at.right), v);
            else if (it.live == L::HudPosition && v >= 0 && v < hud::Custom)
                livecfg::PlaceHud((int)hud::kPlaces[v].right, (int)hud::kPlaces[v].up);
            else
                livecfg::Set(it.live, v);
            break;
        }
        case Src::Switch: quad::SetSwitch(it.sw, v); break;
        case Src::HudShow: hud::SetEnabled(v != 0); break;
        case Src::NrOn: nr::SetFinal(v != 0); break;
        case Src::DlssOn: dlaa::SetGameTaaSwitch(v ? 0 : 1); break;
        case Src::Upscaler: dlaa::SetUpscalerSwitch(v); break;
    }
}

void ClearValue(const Item& it) {
    switch (it.src) {
        case Src::Knob: nr::ClearKnob(it.knob); break;
        case Src::Live: livecfg::Clear(it.live); break;
        case Src::Switch: quad::SetSwitch(it.sw, IniSwitch(it.sw)); break;
        case Src::HudShow: hud::SetEnabled(IniCfg().fpsHud.enabled); break;
        case Src::NrOn:
            if (nr::FinalOn() != NrIni()) nr::SetFinal(NrIni());
            if (!NrIni()) nr::ClearSession();
            break;
        case Src::DlssOn:
            if (Cfg().dlaa) dlaa::SetGameTaaSwitch(IniCfg().dlaa ? 0 : 1);
            break;
        case Src::Upscaler:
            if (Changed(it)) dlaa::SetUpscalerSwitch(IniCfg().dlaaUpscaler);
            break;
    }
}

// A knob's value as the ini writes it (common.cpp reads it back to the same knob value).
std::string KnobText(K k, int v) {
    char b[32];
    switch (k) {
        case K::Style:
        case K::Preset:
        case K::AutoMask:
        case K::Outer: snprintf(b, sizeof(b), "%d", v); break;
        case K::OuterRes: snprintf(b, sizeof(b), "%.3g", 1.0 / (double)(std::max)(v, 1)); break;  // 2 -> 0.5
        case K::OuterSeparate: return v ? "separate" : "shared";
        default: snprintf(b, sizeof(b), "%.2f", (double)v / 100.0); break;  // percent knobs
    }
    return b;
}

// The item's key in qvfr.ini and its value now as the ini writes it.
struct IniEntry {
    std::string section, key, value;
};
IniEntry IniOf(const Item& it) {
    const int v = ValueOf(it);
    switch (it.src) {
        case Src::Knob: {
            static const struct {
                K knob;
                const char *section, *key;
            } keys[] = {{K::Intensity, "nr", "intensity"},         {K::Style, "nr", "style"},
                        {K::Preset, "nr", "preset"},               {K::Strength, "nr", "strength"},
                        {K::LocalTone, "nr", "local_tone"},        {K::LocalStructure, "nr", "local_structure"},
                        {K::AutoMask, "nr", "auto_mask"},          {K::Outer, "nr", "outer"},
                        {K::OuterRes, "nr", "outer_resolution"},   {K::OuterArea, "nr", "outer_area"},
                        {K::OuterSeparate, "nr", "outer_atlas"},   {K::Smoothen, "quad", "smoothen_focus_view_edges"}};
            for (const auto& k : keys)
                if (k.knob == it.knob) return {k.section, k.key, KnobText(it.knob, v)};
            return {};
        }
        case Src::Live: return {livecfg::Section(it.live), livecfg::IniKey(it.live),
                                livecfg::IniText(it.live, livecfg::Get(it.live))};
        case Src::Switch: {
            const SwitchIni* s = SwitchOf(it.sw);
            // A tester's mode=instancing stays with the switch (Cfg: a change waits for a restart).
            const bool inst = v && s && s->field == &Config::mvr && Cfg().mvrInstancing;
            return s ? IniEntry{s->section, s->key, inst ? "instancing" : v ? s->on : s->off} : IniEntry{};
        }
        case Src::HudShow: return {"fps_hud", "enabled", v ? "1" : "0"};
        case Src::NrOn: return {"nr", "mode", v ? "final" : "off"};
        case Src::DlssOn: return {"dlaa", "mode", v ? (Upscales() ? "dlss" : "dlaa") : "off"};
        case Src::Upscaler: return {"dlaa", "upscaler", v ? "fsr" : "dlss"};
    }
    return {};
}

// The changed options, each once (two rows switch DLSS5).
std::vector<const Item*> ChangedItems() {
    std::vector<const Item*> items;
    bool nrOn = false;
    for (const Item& it : Items()) {
        if (Passive(it) || !Changed(it)) continue;
        if (it.src == Src::NrOn && std::exchange(nrOn, true)) continue;
        items.push_back(&it);
    }
    return items;
}

int ChangedCount() { return (int)ChangedItems().size(); }

int OptionOf(const Item& it, int v) {
    for (int k = 0; k < it.count; ++k)
        if ((it.values ? it.values[k] : it.min + k) == v) return k;
    return -1;
}

int OptionValue(const Item& it, int k) { return it.values ? it.values[k] : it.min + k; }

bool IsScale(const Item& it) {
    return it.src == Src::Live &&
           (it.live == L::RenderScale || it.live == L::OuterRenderScale || it.live == L::FocusRenderScale);
}

// A Choice's text for a value not among its options (a scale typed into the ini, a model's default).
std::string OtherText(const Item& it, int v) {
    if (it.live == L::Preset || it.live == L::OuterPreset || it.live == L::FocusPreset)
        return v <= 0 ? "Default" : std::string(1, (char)('A' + v - 1));
    if (IsScale(it)) return Fmt("%.0f%%", v);
    if (it.live == L::HudPosition) return "Custom";
    return std::to_string(v);
}

void SetStatus(const std::string& s) {
    g.status = s;
    g.statusUntil = NowMs() + 4000;
}

// The changed options into qvfr.ini (in place, comments and order kept, atomic replace), the live settings read again
// at once, and the session values back to the ini (which now has them), so nothing jumps.
void Save() {
    const std::vector<const Item*> items = ChangedItems();
    if (items.empty()) {
        SetStatus("Nothing to save");
        return;
    }
    config::IniFile ini;
    const fs::path path = IniFile();
    if (!ini.Load(path)) {
        SetStatus("Cannot read qvfr.ini");
        Log("Panel: cannot read %s; nothing saved", Narrow(path.wstring()).c_str());
        return;
    }
    std::string list;
    auto set = [&](const IniEntry& e) {
        if (e.key.empty()) return;
        ini.Set(e.section.c_str(), e.key.c_str(), e.value);
        list += (list.empty() ? "" : ", ") + std::string("[") + e.section + "] " + e.key + "=" + e.value;
    };
    bool scales = false;
    for (const Item* it : items) {
        scales |= IsScale(*it);
        set(IniOf(*it));
        if (it->src == Src::Live && it->live == L::Reflections)
            set({"debug", "bonnet_one_image", ValueOf(*it) ? "1" : "0"});
        if (it->src == Src::Live && it->live == L::TaaFix)
            set({"debug", "taa_motion_fix", ValueOf(*it) ? "1" : "0"});
    }
    // A DLSS mode needs [dlaa] mode to match. Without mode=dlss the ini's other scale has no effect and may be an old
    // one, so it is written too.
    if (const std::string mode = ini.GetOr("dlaa", "mode", "off"); scales && mode != "off") {
        const char* want = Upscales() ? "dlss" : "dlaa";
        if (mode != "dlss")
            for (const Item& it : Items())
                if (IsScale(it) && Shown(it) && std::find(items.begin(), items.end(), &it) == items.end())
                    set(IniOf(it));
        if (mode != want) set({"dlaa", "mode", want});
    }
    if (!ini.Save(path)) {
        SetStatus("Cannot write qvfr.ini");
        Log("Panel: cannot write %s; nothing saved", Narrow(path.wstring()).c_str());
        return;
    }
    ReloadConfig(true);
    for (const Item* it : items) {
        if (it->src == Src::Knob || it->src == Src::Live) ClearValue(*it);
        if (it->src == Src::NrOn && NrIni()) nr::ClearSession();  // the ini has it on now
    }
    SetStatus("Saved " + std::to_string(items.size()));
    Log("Panel: saved to qvfr.ini: %s", list.c_str());
}

void Restore() {
    for (const Item& it : Items())
        if (!Passive(it)) ClearValue(it);
    g.statusUntil = 0;
    Log("Panel: every change back to the ini");
}

std::string TextOf(const Item& it, int v) {
    if (it.kind == R::Toggle) return v ? "ON" : "OFF";
    if (it.kind == R::Choice) return OptionOf(it, v) < 0 ? OtherText(it, v) : "";
    if (it.live == L::HudHorizontal || it.live == L::HudVertical) {
        const bool h = it.live == L::HudHorizontal;
        return v ? std::to_string(std::abs(v)) + "\xC2\xB0 " + (v < 0 ? (h ? "left" : "down") : (h ? "right" : "up")) : "Centre";
    }
    return Fmt(it.fmt ? it.fmt : "%.0f", (double)v / (double)it.div);
}

// ---------------------------------------------------------------- changes

void Apply(const Item& it, int v, const char* how) {
    if (it.src == Src::NrOn && !Cfg().dlaa) {
        // NR takes DLSS's motion vectors and depth, and DLSS starts with the game.
        Log("Panel: Neural Rendering needs NVIDIA DLSS, which is off in this game session");
        return;
    }
    if (Unavailable(it)) return;
    if (v == ValueOf(it)) return;
    SetValue(it, v);
    // DLSS5 works on DLSS's motion vectors and depth: off with DLSS, and DLSS on with it.
    if (it.src == Src::DlssOn && !v && nr::FinalOn()) {
        nr::SetFinal(false);
        Log("Panel: NVIDIA DLSS5 off with NVIDIA DLSS");
    }
    if (it.src == Src::NrOn && v && !DlssRuns()) {
        dlaa::SetGameTaaSwitch(0);
        Log("Panel: NVIDIA DLSS on for NVIDIA DLSS5");
    }
    Log("Panel: %s = %s (%s)", it.logName ? it.logName : it.label, it.kind == R::Choice && OptionOf(it, ValueOf(it)) >= 0
                                             ? it.names[OptionOf(it, ValueOf(it))]
                                             : TextOf(it, ValueOf(it)).c_str(),
        how);
}

// dir: -1/+1 a step (Left/Right), 0 Enter.
void Change(const Item& it, int dir) {
    if (Passive(it)) return;
    const int v = ValueOf(it);
    if (it.kind == R::Toggle) {
        Apply(it, v ? 0 : 1, "keys");
        return;
    }
    if (!dir) return;
    if (it.kind == R::Choice) {
        int k = OptionOf(it, v);
        if (k >= 0) {
            k = std::clamp(k + dir, 0, it.count - 1);
        } else {  // not one of the options: the nearest one
            int best = 0;
            for (int i = 1; i < it.count; ++i)
                if (std::abs(OptionValue(it, i) - v) < std::abs(OptionValue(it, best) - v)) best = i;
            k = best;
        }
        Apply(it, OptionValue(it, k), "keys");
        return;
    }
    Apply(it, std::clamp(v + dir * it.step, it.min, it.max), "keys");
}

// A bar's fraction to a value on the item's steps.
int FromFraction(const Item& it, float f) {
    const float raw = it.min + f * (float)(it.max - it.min);
    const int steps = (int)std::lround((raw - (float)it.min) / (float)it.step);
    return std::clamp(it.min + steps * it.step, it.min, it.max);
}

// ---------------------------------------------------------------- keys and mouse

void FirstRow() {
    const auto rows = Rows();
    g.sel = -1;
    for (int i = 0; i < (int)rows.size(); ++i)
        if (!Passive(*rows[i])) {
            g.sel = i;
            return;
        }
}

void OpenTab(Tab t) {
    if (t == g.tab) return;
    g.tab = t;
    FirstRow();
    g.ui.Reveal(g.sel);
    g.dragRow = -1;
    g.dragScroll = false;
}

void StepTab(int dir) {
    const auto tabs = Tabs();
    int i = 0;
    for (int k = 0; k < (int)tabs.size(); ++k)
        if (tabs[k] == g.tab) i = k;
    OpenTab(tabs[(i + dir + (int)tabs.size()) % (int)tabs.size()]);
}

// Up/Down through the rows; past the first the tab bar, past the last the action bar.
void Move(int dir) {
    const auto rows = Rows();
    int i = g.sel;
    do {
        i += dir;
    } while (i >= 0 && i < (int)rows.size() && Passive(*rows[i]));
    if (i < 0)
        g.zone = V::Tabs;
    else if (i >= (int)rows.size())
        g.zone = V::Actions;
    else
        g.sel = i;
}

// 0 Save, 1 Restore, 2 Close (in the key line under them).
void Press(int action) {
    if (action == 0) {
        Save();
    } else if (action == 1) {
        Restore();
    } else {
        g.open = false;
        g.action = 0;
        Log("Panel: closed (Close)");
    }
}

// The keys are polled; panel_input.h takes them out of the game's DirectInput keyboard.
// A navigation key that fired this frame (a press, or a repeat while held), 0 none.
int NavKey() {
    static const int keys[] = {VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_RETURN, VK_ESCAPE};
    const double now = NowMs();
    for (int k : keys) {
        if (!(GetAsyncKeyState(k) & 0x8000)) {
            if (g.held == k) g.held = 0;
            continue;
        }
        if (g.held != k) {
            g.held = k;
            g.next = now + 400;
            return k;
        }
        if (k != VK_RETURN && k != VK_ESCAPE && now >= g.next) {
            g.next = now + 70;
            return k;
        }
    }
    return 0;
}

void Key(int vk) {
    if (!vk) return;
    if (vk == VK_ESCAPE) {
        g.open = false;
        Log("Panel: closed (Esc)");
        return;
    }
    const auto rows = Rows();
    switch (g.zone) {
        case V::Tabs:
            if (vk == VK_LEFT || vk == VK_RIGHT) StepTab(vk == VK_RIGHT ? 1 : -1);
            if (vk == VK_DOWN || vk == VK_RETURN) {
                g.zone = V::Rows;
                if (g.sel < 0) FirstRow();
                g.ui.Reveal(g.sel);
            }
            break;
        case V::Actions:  // Save and Restore side by side, Close under Restore
            if ((vk == VK_LEFT || vk == VK_RIGHT) && g.action < 2) g.action = 1 - g.action;
            if (vk == VK_DOWN) g.action = 2;
            if (vk == VK_UP) {
                if (g.action == 2)
                    g.action = 1;
                else
                    g.zone = V::Rows;
                if (g.zone == V::Rows) g.ui.Reveal(g.sel);
            }
            if (vk == VK_RETURN) Press(g.action);
            break;
        case V::Rows:
            if (g.sel < 0 || g.sel >= (int)rows.size()) FirstRow();
            if (vk == VK_UP) Move(-1);
            if (vk == VK_DOWN) Move(1);
            if (g.sel < 0) break;
            g.ui.Reveal(g.sel);
            if (vk == VK_LEFT) Change(*rows[g.sel], -1);
            if (vk == VK_RIGHT) Change(*rows[g.sel], 1);
            if (vk == VK_RETURN) Change(*rows[g.sel], 0);
            break;
    }
}

void Mouse() {
    const panelinput::Mouse m = panelinput::TakeMouse();
    const bool moved = m.dx != 0 || m.dy != 0;
    if (g.dragPanel) {  // the panel follows the mouse; the pointer stays where it grabbed it
        const Config& c = Cfg();
        const float step = c.panelWidthM * kMouseScale / (float)kW;  // m per count, as far as the pointer would go
        g.movedRight = std::clamp(g.movedRight + m.dx * step, -kMaxMoveM, kMaxMoveM);
        g.movedDown = std::clamp(c.panelDownM + g.movedDown + m.dy * step, -kMaxMoveM, kMaxMoveM) - c.panelDownM;
        g.left = m.left;
        if (m.left) return;
        g.dragPanel = false;
        Log("Panel: moved to %.2f m right, %.2f m down until the game ends", g.movedRight, c.panelDownM + g.movedDown);
        return;
    }
    if (moved) {
        g.cx = std::clamp(g.cx + m.dx * kMouseScale, 0.0f, (float)kW - 1);
        g.cy = std::clamp(g.cy + m.dy * kMouseScale, 0.0f, (float)g.ui.ContentHeight() - 1);  // the part shown
        g.cursor = true;
    }
    const bool click = m.left && !g.left;
    if (!m.left) {
        g.dragRow = -1;
        g.dragScroll = false;
    }
    g.left = m.left;
    const bool scrolled = m.wheel != 0 && g.dragRow < 0 && !g.dragScroll;
    if (scrolled) g.ui.ScrollBy(-m.wheel * kWheelPx);
    if (!g.cursor || (!moved && !click && !scrolled && g.dragRow < 0)) return;
    if (g.dragScroll) {
        g.ui.DragScroll(g.cy, false);
        return;
    }
    const auto rows = Rows();
    if (g.dragRow >= 0 && g.dragRow < (int)rows.size()) {
        const float f = g.ui.BarFraction(g.dragRow, g.cx);
        if (f >= 0) Apply(*rows[g.dragRow], FromFraction(*rows[g.dragRow], f), "mouse");
        return;
    }
    const panelui::Hit hit = g.ui.HitTest(g.cx, g.cy);
    const bool row = (hit.kind == panelui::Hit::Row || hit.kind == panelui::Hit::Option ||
                      hit.kind == panelui::Hit::Bar) &&
                     hit.index >= 0 && hit.index < (int)rows.size() && !Passive(*rows[hit.index]);
    if (row) {  // the row under the pointer is the selected one
        g.zone = V::Rows;
        g.sel = hit.index;
    }
    if (!click) return;
    switch (hit.kind) {
        case panelui::Hit::Tab: {
            const auto tabs = Tabs();
            if (hit.index >= 0 && hit.index < (int)tabs.size()) OpenTab(tabs[hit.index]);
            g.zone = V::Rows;
            break;
        }
        case panelui::Hit::Title: g.dragPanel = true; break;
        case panelui::Hit::Scroll:
            g.dragScroll = true;
            g.ui.DragScroll(g.cy, true);
            break;
        case panelui::Hit::Action:
            g.zone = V::Actions;
            g.action = std::clamp(hit.index, 0, 2);
            Press(g.action);
            break;
        case panelui::Hit::Option:
            if (row && hit.option >= 0 && hit.option < rows[hit.index]->count)
                Apply(*rows[hit.index], OptionValue(*rows[hit.index], hit.option), "mouse");
            break;
        case panelui::Hit::Bar:
            if (row) {
                Apply(*rows[hit.index], FromFraction(*rows[hit.index], hit.fraction), "mouse");
                g.dragRow = hit.index;
            }
            break;
        case panelui::Hit::Row:
            if (row && rows[hit.index]->kind == R::Toggle) Apply(*rows[hit.index], ValueOf(*rows[hit.index]) ? 0 : 1, "mouse");
            break;
        default: break;
    }
}

// ---------------------------------------------------------------- the column right of the rows

// Once a second: NR's cost on the game's queue (the large figure), the frame rate, the GPU and CPU frame and NR's parts
// over the last second.
void UpdateStats() {
    const double now = NowMs();
    if (g.statsAt > 0 && now - g.statsAt < 1000) return;
    const frame::Totals f = frame::LiveTotals();
    const nr::Totals n = nr::LiveTotals();
    const bool base = g.statsAt <= 0;
    const frame::Totals pf = g.frames;
    const nr::Totals pn = g.nr;
    g.statsAt = now;
    g.frames = f;
    g.nr = n;
    std::vector<panelui::Stat> s = {{"...", "Frame rate"}, {"...", "GPU frame"}, {"...", "CPU frame"}}, parts;
    std::string big = "...";
    g.statsNote = "Measuring";
    if (!gpu::Enabled()) s[1].value = "Off ([timing] gpu=0)";
    if (!base) {
        const uint64_t di = f.intervals - pf.intervals;
        if (di) {
            const double ms = (f.intervalMs - pf.intervalMs) / (double)di;
            s[0].value = ms > 0 ? Fmt("%.0f fps", 1000.0 / ms) : "-";
        }
        const uint64_t dg = f.gpuFrames - pf.gpuFrames;
        if (gpu::Enabled() && dg) s[1].value = Fmt("%.2f ms", (f.gpuMs - pf.gpuMs) / (double)dg);
        const uint64_t dc = f.cpuFrames - pf.cpuFrames;
        if (dc) s[2].value = Fmt("%.2f ms", (f.cpuMs - pf.cpuMs) / (double)dc);
        const perf::NrCost nc = perf::MeasureNr(pn, n);
        if (!nc.valid) {
            big = "-";
            g.statsNote = perf::NrIdleNote();
        } else {
            big = Fmt("%.2f", nc.totalMs);
            parts = {{Fmt("%.2f ms", nc.modelMs), "Model"},
                     {Fmt("%.2f ms", nc.queueMs), "Queue switches"},
                     {Fmt("%.2f ms", nc.guidesMs), "Guides"},
                     {Fmt("%.2f ms", nc.packMs + nc.unpackMs), "Pack and unpack"}};
            if (nc.atlasMp > 0) parts.push_back({Fmt("%.1f MP", nc.atlasMp), "Atlas"});
            g.statsNote.clear();
        }
    }
    g.stats = std::move(s);
    g.details = std::move(parts);
    g.statsBig = std::move(big);
}

panelui::Preview Preview();

// The performance overlay in the view, as the settings app shows it: the full one is 880 x 390 px, the minimal one
// 748 x 60 px.
panelui::Place OverlayPlace() {
    const hud::Settings& s = Cfg().fpsHud;
    const hud::Angles at = hud::AnglesOf(s);
    auto degrees = [&](uint32_t px) {
        return 2 * std::atan(hud::QuadWidthM(s, px) / 2 / s.distanceM) * 180 / 3.14159265f;
    };
    return {"Position in your view", at.right, at.up, degrees(s.details ? 880 : 748), degrees(s.details ? 390 : 60)};
}

// The column right of the rows: label and value rows, one large figure, a hotkey as keys, a note, the preview.
void Side(V& v) {
    const Config& c = Cfg();
    switch (g.tab) {
        case Tab::Rendering: {
            const quad::Info q = quad::GetInfo();
            v.sideHead = "This session";
            v.stats.push_back({!QuadSession() ? "Off" : q.on ? "On, " + c.preset : "Not running", "Quad views"});
            v.stats.push_back({g.noTaa       ? "Need TAA"
                               : !c.dlaa     ? "Off"
                               : !DlssRuns() ? "Game's TAA"
                               : Upscales()  ? "Upscaling"
                               : Fsr()       ? "Native AA"
                                             : "DLAA",
                               g.noTaa ? "DLSS and FSR" : Fsr() ? "FSR" : "DLSS"});
            v.preview = Preview();
            break;
        }
        case Tab::EyeTracking: {
            const quad::Info q = quad::GetInfo();
            v.sideHead = "Eye tracker";
            if (!q.on) {
                v.stats.push_back({"Not running", "Quad views"});
                break;
            }
            switch (q.src) {
                case quad::SrcLive: v.stats = {{"Tracking", "State"}, {"Follows your gaze", "Focus"}}; break;
                case quad::SrcHeld: v.stats = {{"Eyes lost", "State"}, {"Holds the last gaze", "Focus"}}; break;
                case quad::SrcFrozen: v.stats = {{"Frozen", "State"}, {"Holds the frozen gaze", "Focus"}}; break;
                default:
                    v.stats = {{SwitchValue("follow_gaze") ? "No valid gaze" : "Off", "State"}, {"Straight ahead", "Focus"}};
                    break;
            }
            const float sx = q.dfr ? c.focusSectionX : c.fixedSectionX, sy = q.dfr ? c.focusSectionY : c.fixedSectionY;
            char b[48];
            snprintf(b, sizeof(b), "%.0f x %.0f%%", sx * 100.0, sy * 100.0);
            v.stats.push_back({b, "Focus area"});
            break;
        }
        case Tab::Dlss5:
            UpdateStats();
            v.sideHead = "Last second";
            v.bigValue = g.statsBig;
            v.bigLabel = "ms DLSS5 on the GPU";
            v.stats = g.stats;
            v.detailsHead = "DLSS5 cost";
            v.details = g.details;
            v.sideNote = c.dlaa ? g.statsNote : "DLSS is off in this game session";
            break;
        case Tab::Framegen: {
            v.sideHead = "Now";
            if (runtime::OpenXrPath() && !xrlayer::Loaded()) {
                v.stats = {{"Not available", "State"}};
                v.sideNote = "On OpenXR it needs the mod's OpenXR layer";
                break;
            }
            const framegen::Block b = framegen::Now();
            v.stats = {{!c.FramegenWarps()                  ? "Off"
                        : b == framegen::Block::None        ? "2x"
                        : b == framegen::Block::FullRate    ? "Full rate"
                        : b == framegen::Block::NoImage || b == framegen::Block::Starting ? "Waiting"
                                                                                          : "Not running",
                        "State"}};
            if (c.FramegenWarps()) v.sideNote = framegen::PlayerText(b);
            break;
        }
        case Tab::Hud:
            v.place = OverlayPlace();
            v.sideHead = "Hotkey";
            if (c.fpsHud.hotkey && c.fpsHud.key) {
                v.keys = keys::Caps(c.fpsHud.modifier, c.fpsHud.key);
                v.sideNote = "Shows or hides the performance overlay at any time";
            } else {
                v.sideNote = "No hotkey: [fps_hud] hotkey=0";
            }
            break;
        default: break;
    }
}

std::string SizeText(uint32_t rw, uint32_t rh, uint32_t w, uint32_t h) {
    char b[64];
    if (rw && rh && (rw != w || rh != h))
        snprintf(b, sizeof(b), "%u x %u to %u x %u px", rw, rh, w, h);
    else
        snprintf(b, sizeof(b), "%u x %u px", w, h);
    return b;
}

// The left eye's quad views, the focus area looking straight ahead (shifted by the focus shift, not by the gaze), as the
// settings app's preview.
panelui::Preview Preview() {
    panelui::Preview p;
    const quad::Info q = quad::GetInfo();
    if (QuadSession() && q.on && q.gridW && q.gridH && q.windowW && q.windowH) {
        const Config& c = Cfg();
        const bool follow = SwitchValue("follow_gaze") != 0;
        auto place = [](float size, float shift) {
            return std::clamp(0.5f - shift / 2 - size / 2, 0.0f, (std::max)(1 - size, 0.0f));
        };
        p.show = true;
        p.head = "Quad views preview";
        p.aspect = (float)q.gridH / (float)q.gridW;
        p.areaW = (float)q.windowW / (float)q.gridW;
        p.areaH = (float)q.windowH / (float)q.gridH;
        p.areaX = place(p.areaW, follow ? c.focusOffsetX : c.fixedOffsetX);
        p.areaY = place(p.areaH, follow ? c.focusOffsetY : c.fixedOffsetY);
        p.sharp = nr::Smoothen(c.smoothen);
        p.outerDensity = (float)q.outerW / (float)q.gridW;
        p.focusDensity = (float)q.focusW / (float)q.windowW;
        p.gridW = q.gridW;
        p.gridH = q.gridH;
        p.outerW = q.sceneOuterW ? q.sceneOuterW : q.outerW;
        p.outerH = q.sceneOuterH ? q.sceneOuterH : q.outerH;
        p.focusW = q.sceneFocusW ? q.sceneFocusW : q.focusW;
        p.focusH = q.sceneFocusH ? q.sceneFocusH : q.focusH;
        p.outerSize = SizeText(q.sceneOuterW, q.sceneOuterH, q.outerW, q.outerH);
        p.focusSize = SizeText(q.sceneFocusW, q.sceneFocusH, q.focusW, q.focusH);
    }
    return p;
}

// Under a mode's tiles, as in the settings app: the size rendered and the view's when DLSS upscales, else the size.
std::string ModeCaption(const Item& it) {
    const quad::Info q = quad::GetInfo();
    uint32_t rw = 0, rh = 0, w = 0, h = 0;
    if (it.live == L::FocusRenderScale) {
        rw = q.sceneFocusW, rh = q.sceneFocusH, w = q.focusW, h = q.focusH;
    } else if (it.live == L::OuterRenderScale) {
        rw = q.sceneOuterW, rh = q.sceneOuterH, w = q.outerW, h = q.outerH;
    }
    if (!q.on || !w || !h) return {};
    char b[80];
    if (rw && rh && (rw != w || rh != h))
        snprintf(b, sizeof(b), "%u x %u, upscaled to %u x %u", rw, rh, w, h);
    else
        snprintf(b, sizeof(b), "%u x %u, no upscaling", w, h);
    return b;
}

V Picture() {
    V v;
    v.title = "Mod settings";
    const auto tabs = Tabs();
    for (int i = 0; i < (int)tabs.size(); ++i) {
        v.tabs.push_back(kTabNames[(int)tabs[i]]);
        if (tabs[i] == g.tab) v.tab = i;
    }
    for (const Item* it : Rows()) {
        R r;
        r.kind = it->kind;
        r.label = it->label;
        if (it->desc) r.desc = it->desc;
        if (it->optLabel) r.optionsLabel = it->optLabel;
        r.tiles = it->tiles;
        if (!Passive(*it)) {
            const int val = ValueOf(*it);
            r.value = TextOf(*it, val);
            r.on = it->kind == R::Toggle && val != 0;
            r.changed = Changed(*it);
            r.dim = !InEffect(*it);
            if (it->kind == R::Value) r.fill = (float)(val - it->min) / (float)(std::max)(it->max - it->min, 1);
            if (it->kind == R::Choice) {
                for (int k = 0; k < it->count; ++k)
                    r.options.push_back(it->tiles && k == 0 && Fsr() ? "Native AA" : it->names[k]);
                r.option = OptionOf(*it, val);
            }
            if (it->tiles) {
                for (int k = 0; k < it->count; ++k) {
                    const float scale = (float)OptionValue(*it, k) / 100.0f;
                    r.optionNumbers.push_back(std::to_string(OptionValue(*it, k)));
                    r.optionBars.push_back(scale * scale);
                }
                r.caption = ModeCaption(*it);
                if (r.option < 0)
                    r.caption = "Custom " + OtherText(*it, val) + (r.caption.empty() ? "" : ", ") + r.caption;
            }
        }
        if (it->hint) r.hint = it->hint;
        if (it->gazeKey) r.keys = keys::Caps(Cfg().gazeKeyMod, Cfg().gazeKey);
        if (it->tiles && Unavailable(*it) && Cfg().dlaa) r.hint = "Changes only in a game started with upscaling";
        if ((it->need & NeedMvr) && Cfg().mvr && quad::GetInfo().on && Unavailable(*it))
            r.hint = "Does not run in this game: the graphics card or the game build does not support it";
        if ((it->need & NeedNrFiles) && !NrFiles())
            r.hint = "Needs NVIDIA's model nvngx_dlssnr.dll in x64\\qvfr: see NVIDIA DLSS5 in the settings app";
        v.rows.push_back(std::move(r));
    }
    v.selected = g.sel;
    v.zone = g.zone;
    const int changed = ChangedCount();
    v.actions = {"Save to qvfr.ini", "Restore"};
    v.actionDim = {changed == 0, changed == 0};
    v.action = g.action;
    if (NowMs() < g.statusUntil)
        v.status = g.status;
    else if (changed)
        v.status = std::to_string(changed) + (changed == 1 ? " change" : " changes") + " not saved";
    else
        v.status = "Every option as in qvfr.ini";
    Side(v);
    v.cursor = g.cursor;
    v.cursorX = g.cx;
    v.cursorY = g.cy;
    return v;
}

// ---------------------------------------------------------------- the overlay

// In the seated space like the game's HUD: ahead of and below the seated origin, tilted to face the eyes. The ini's
// place is the centre of the whole texture; a shorter picture keeps the top edge there (the tabs stay in place) and its
// centre moves up along the panel. OpenComposite draws overlays upright and takes the matrix's diagonal as their scale:
// no tilt there, or the panel gets flatter and its distance depends on its height. h: the picture's height in px.
void Place(vr::IVROverlay* ov, unsigned h) {
    const Config& c = Cfg();
    const float down = c.panelDownM + g.movedDown;
    const float want[6] = {c.panelWidthM, c.panelDistanceM, down, c.panelTiltDeg, g.movedRight, (float)h};
    if (std::equal(want, want + 6, g.placed)) return;
    // A new size has its own line (Apply), a drag one at its end (Mouse).
    const bool moved = !g.dragPanel && !std::equal(want + 1, want + 5, g.placed + 1);
    std::copy(want, want + 6, g.placed);
    const float tilt = runtime::OpenXrPath() ? 0.0f : c.panelTiltDeg;
    const float a = tilt * 3.14159265f / 180.0f, ca = std::cos(a), sa = std::sin(a);
    const float rise = c.panelWidthM * (float)(kH - (std::min)(h, kH)) / (float)kW / 2;  // m along the panel's up axis
    vr::HmdMatrix34_t m{};
    m.m[0][0] = 1;
    m.m[1][1] = ca;
    m.m[1][2] = sa;
    m.m[0][3] = g.movedRight;
    m.m[1][3] = -down + rise * ca;
    m.m[2][1] = -sa;
    m.m[2][2] = ca;
    m.m[2][3] = -c.panelDistanceM - rise * sa;
    ov->SetOverlayWidthInMeters(g.handle, c.panelWidthM);
    ov->SetOverlayTransformAbsolute(g.handle, vr::TrackingUniverseSeated, &m);
    if (moved)
        Log("Panel: overlay %.2f m wide, %.2f m ahead, %.2f m down, %.2f m right, tilted %.0f deg (seated space)",
            c.panelWidthM, c.panelDistanceM, down, g.movedRight, tilt);
}

bool EnsureOverlay(vr::IVROverlay* ov) {
    if (g.created) return true;
    vr::EVROverlayError e = ov->CreateOverlay(kOverlayKey, "QVFR settings", &g.handle);
    if (e == vr::VROverlayError_KeyInUse) e = ov->FindOverlay(kOverlayKey, &g.handle);
    if (e != vr::VROverlayError_None) {
        Log("Panel: CreateOverlay failed (error %d); the panel is off for the session", (int)e);
        g.failed = true;
        return false;
    }
    ov->SetOverlayAlpha(g.handle, 1.0f);
    g.created = true;
    for (float& p : g.placed) p = -1;
    g.boundsH = 0;
    Log("Panel: overlay %s (0x%llX)", kOverlayKey, (unsigned long long)g.handle);
    return true;
}

void Tick() {
    const Config& c = Cfg();
    panelinput::SetHotkey(c.panelKeyMod, c.panelKey);
    if (c.panelKey) panelinput::Start();
    if (c.panelKey && Pressed(c.panelKeyMod, c.panelKey, g.hotkeyDown) && !g.failed) {
        g.open = !g.open;
        g.statsAt = 0;       // new measurements from the opening on
        g.held = VK_ESCAPE;  // no key of the open panel fires from the hotkey's press
        g.cursor = false;
        g.cx = kW / 2.0f;
        g.cy = g.ui.ContentHeight() / 2.0f;
        g.dragRow = -1;
        g.dragScroll = false;
        g.dragPanel = false;
        g.zone = V::Tabs;  // the keys start on the open tab, the one it was closed on
        g.action = 0;
        FirstRow();
        g.ui.Reveal(g.sel);
        g.left = true;  // a button held at the opening is no click
        Log("Panel: %s", g.open ? "open" : "closed");
    }
    // The game's resolves tell whether its TAA runs; without any (a menu, or no TAA) its settings file does.
    if (const uint64_t n = dlaa::GameResolves(); n != g.resolves) {
        g.resolves = n;
        g.resolvesAt = NowMs();
    }
    if (g.open)
        g.noTaa = (!g.resolves || NowMs() - g.resolvesAt > 1000) && sysinfo::GameSetting("temporalantialiasenabled") == "0";
    // The tab may go (DLSS5 off in a reloaded ini), the rows change with the session.
    const auto tabs = Tabs();
    if (std::find(tabs.begin(), tabs.end(), g.tab) == tabs.end()) {
        g.tab = Tab::Rendering;
        FirstRow();
        g.ui.Reveal(g.sel);
    }
    if (const auto rows = Rows(); g.sel < 0 || g.sel >= (int)rows.size() || Passive(*rows[g.sel])) FirstRow();
    panelinput::SetOpen(g.open && !g.failed);
    if (g.open && !g.failed) {
        Key(NavKey());
        if (g.open && g.ui.ready()) Mouse();
    }
    vr::IVROverlay* ov = wrap::RealOverlay();
    if (!g.open || g.failed) {
        if (g.shown && ov) ov->HideOverlay(g.handle);
        g.shown = false;
        return;
    }
    ID3D11DeviceContext* ctx = gpu::Context();
    if (!ctx || !ov) return;
    if (!g.ui.ready() || g.gen != gpu::Generation()) {
        g.ui.Release();
        ID3D11Device* dev = nullptr;
        ctx->GetDevice(&dev);
        const bool ok = dev && g.ui.Init(dev, kW, kH);
        if (dev) dev->Release();
        g.gen = gpu::Generation();
        if (!ok) {
            Log("Panel: no picture (%s); the panel is off for the session", g.ui.why().c_str());
            g.failed = true;
            return;
        }
    }
    g.ui.Set(Picture());
    g.ui.Render(ctx);
    if (!EnsureOverlay(ov)) return;
    const unsigned h = (std::max)(g.ui.ContentHeight(), 1u);
    if (h != g.boundsH) {
        const vr::VRTextureBounds_t b{0, 0, 1, (float)h / (float)kH};
        ov->SetOverlayTextureBounds(g.handle, &b);
        g.boundsH = h;
    }
    Place(ov, h);
    vr::Texture_t t{g.ui.Texture(), vr::API_DirectX, vr::ColorSpace_Gamma};
    vr::EVROverlayError e{};
    if (!framegen::ovr::OverlayTexture(ov, g.handle, &t, e)) ov->SetOverlayTexture(g.handle, &t);
    if (!g.shown) {
        ov->ShowOverlay(g.handle);
        g.shown = true;
    }
}

}  // namespace

void OnSubmit(vr::EVREye eye) {
    if (eye != vr::Eye_Right) return;
    Protect("frame", [] { Tick(); });
}

void Shutdown() {
    panelinput::SetOpen(false);
    Protect("shutdown", [] {
        vr::IVROverlay* ov = wrap::RealOverlay();
        if (g.created && ov) ov->DestroyOverlay(g.handle);
        g.created = g.shown = false;
        g.handle = vr::k_ulOverlayHandleInvalid;
        g.ui.Release();
        g.open = false;
    });
}

}  // namespace qvfr::panel
