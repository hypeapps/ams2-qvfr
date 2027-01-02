// The settings panel's values over qvfr.ini: see live_cfg.h.
#include "live_cfg.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "common.h"
#include "ini_config.h"
#include "fps_hud_data.h"
#include "presets.h"

namespace qvfr::livecfg {

namespace {

constexpr int kCount = (int)Key::Count;
bool g_set[kCount] = {};
int g_value[kCount] = {};

int Round(float v) { return (int)std::lround(v); }

int From(const Config& c, Key k) {
    switch (k) {
        case Key::GazeHold: return Round(c.gazeHoldS * 10.0f);
        case Key::FocusOffsetX: return Round(c.focusOffsetX * 100.0f);
        case Key::FocusOffsetY: return Round(c.focusOffsetY * 100.0f);
        case Key::FixedOffsetX: return Round(c.fixedOffsetX * 100.0f);
        case Key::FixedOffsetY: return Round(c.fixedOffsetY * 100.0f);
        case Key::Preset: return c.dlaaPreset;
        case Key::OuterPreset: return c.dlaaOuterPreset;
        case Key::FocusPreset: return c.dlaaFocusPreset;
        case Key::RenderScale: return Round(c.dlaaRenderScale * 100.0f);
        case Key::OuterRenderScale: return Round(c.dlaaOuterRenderScale * 100.0f);
        case Key::FocusRenderScale: return Round(c.dlaaFocusRenderScale * 100.0f);
        case Key::FsrSharpness: return Round(c.dlaaFsrSharpness * 100.0f);
        case Key::HudDetails: return c.fpsHud.details ? 1 : 0;
        case Key::HudPosition: return c.fpsHud.position;
        case Key::HudHorizontal: return Round(c.fpsHud.horizontalDeg);
        case Key::HudVertical: return Round(c.fpsHud.verticalDeg);
        case Key::HudDistance: return Round(c.fpsHud.distanceM * 100.0f);
        case Key::HudGazeFade: return c.fpsHud.gazeFade ? 1 : 0;
        case Key::HudScale: return Round(c.fpsHud.scale * 100.0f);
        case Key::PanelSize: return Round(c.panelWidthM / presets::kPanelWidthM * 100.0f);
        case Key::FramegenMode: return (int)c.framegenMode;
        case Key::FramegenBelow: return c.framegenBelowPercent;
        case Key::FramegenFlow: return c.framegenFlow ? 1 : 0;
        case Key::FocusSharpening: return c.focusSharpening ? 1 : 0;
        case Key::FocusSharpeningFilter: return (int)c.focusSharpeningFilter;
        case Key::FocusSharpeningStrength: return Round(c.focusSharpeningStrength * 100.0f);
        case Key::FourViews: return (c.mvrFourViews == 1 || c.mvrFourViews == 3) ? 1 : 0;
        case Key::MirrorsHalf: return (c.mirrorsEvery >= 2 && c.mirrorsEvery <= 4) ? 1 : 0;
        case Key::DisplaysAfterDlss: return c.dlaaDisplays ? 1 : 0;
        case Key::SunEffects: return c.sunEffects ? 1 : 0;
        case Key::Reflections: return (c.bonnetFromOuter && c.bonnetOneImage) ? 1 : 0;
        case Key::TaaFix: return (c.taaViews && c.taaMotionFix) ? 1 : 0;
        case Key::MipBias: return c.dlaaMipBias ? 1 : 0;
        default: return 0;
    }
}

void To(Config& c, Key k, int v) {
    switch (k) {
        case Key::GazeHold: c.gazeHoldS = std::clamp(v, 0, 100) / 10.0f; break;
        case Key::FocusOffsetX: c.focusOffsetX = std::clamp(v, -50, 50) / 100.0f; break;
        case Key::FocusOffsetY: c.focusOffsetY = std::clamp(v, -50, 50) / 100.0f; break;
        case Key::FixedOffsetX: c.fixedOffsetX = std::clamp(v, -50, 50) / 100.0f; break;
        case Key::FixedOffsetY: c.fixedOffsetY = std::clamp(v, -50, 50) / 100.0f; break;
        case Key::Preset: c.dlaaPreset = v; break;
        case Key::OuterPreset: c.dlaaOuterPreset = v; break;
        case Key::FocusPreset: c.dlaaFocusPreset = v; break;
        case Key::RenderScale: if (RenderScalesLive(c)) c.dlaaRenderScale = std::clamp(v, 33, 100) / 100.0f; break;
        case Key::OuterRenderScale:
            if (RenderScalesLive(c)) c.dlaaOuterRenderScale = std::clamp(v, 33, 100) / 100.0f;
            break;
        case Key::FocusRenderScale:
            if (RenderScalesLive(c)) c.dlaaFocusRenderScale = std::clamp(v, 33, 100) / 100.0f;
            break;
        case Key::FsrSharpness: c.dlaaFsrSharpness = std::clamp(v, 0, 100) / 100.0f; break;
        case Key::HudDetails: c.fpsHud.details = v != 0; break;
        case Key::HudPosition: c.fpsHud.position = std::clamp(v, 0, (int)hud::kPositions - 1); break;
        case Key::HudHorizontal: c.fpsHud.horizontalDeg = std::clamp((float)v, -hud::kMaxHorizontalDeg, hud::kMaxHorizontalDeg); break;
        case Key::HudVertical: c.fpsHud.verticalDeg = std::clamp((float)v, -hud::kMaxVerticalDeg, hud::kMaxVerticalDeg); break;
        case Key::HudDistance: c.fpsHud.distanceM = std::clamp(v / 100.0f, hud::kMinDistanceM, hud::kMaxDistanceM); break;
        case Key::HudGazeFade: c.fpsHud.gazeFade = v != 0; break;
        case Key::HudScale: c.fpsHud.scale = std::clamp(v, 50, 200) / 100.0f; break;
        case Key::PanelSize:
            c.panelWidthM = presets::kPanelWidthM * std::clamp(v, presets::kPanelSizeMin, presets::kPanelSizeMax) / 100.0f;
            break;
        case Key::FramegenMode: c.framegenMode = (FramegenMode)std::clamp(v, 0, (int)FramegenMode::Repeat); break;
        case Key::FramegenBelow: c.framegenBelowPercent = std::clamp(v, 50, 98); break;
        case Key::FramegenFlow: c.framegenFlow = v != 0; break;
        case Key::FocusSharpening: c.focusSharpening = v != 0; break;
        case Key::FocusSharpeningFilter:
            c.focusSharpeningFilter = (SharpeningFilter)std::clamp(v, 0, (int)SharpeningFilter::Fxaa2Cas);
            break;
        case Key::FocusSharpeningStrength: c.focusSharpeningStrength = std::clamp(v, 0, 100) / 100.0f; break;
        case Key::FourViews: c.mvrFourViews = v ? 3 : 0; break;
        case Key::MirrorsHalf: c.mirrorsEvery = v ? 2 : 1; break;
        case Key::DisplaysAfterDlss: c.dlaaDisplays = v != 0; break;
        case Key::SunEffects: c.sunEffects = v != 0; break;
        case Key::Reflections: c.bonnetFromOuter = c.bonnetOneImage = (v != 0); break;
        case Key::TaaFix: c.taaViews = c.taaMotionFix = (v != 0); break;
        case Key::MipBias: c.dlaaMipBias = v != 0; break;
        default: break;
    }
}

void RestoreIni(Config& c, Key k) {
    if (k == Key::Reflections) {
        c.bonnetFromOuter = IniCfg().bonnetFromOuter;
        c.bonnetOneImage = IniCfg().bonnetOneImage;
    } else if (k == Key::TaaFix) {
        c.taaViews = IniCfg().taaViews;
        c.taaMotionFix = IniCfg().taaMotionFix;
    } else if (k == Key::FourViews) {
        c.mvrFourViews = IniCfg().mvrFourViews;
    } else if (k == Key::MirrorsHalf) {
        c.mirrorsEvery = IniCfg().mirrorsEvery;
    } else {
        To(c, k, From(IniCfg(), k));
    }
}

}  // namespace

int Get(Key k) { return From(Cfg(), k); }
int Ini(Key k) { return From(IniCfg(), k); }

void Set(Key k, int value) {
    if (k >= Key::Count) return;
    const bool over = value != Ini(k);  // back at the ini's value: nothing over the ini
    g_set[(int)k] = over;
    g_value[(int)k] = value;
    EditCfg([&](Config& c) {
        if (over)
            To(c, k, value);
        else
            RestoreIni(c, k);
    });
}

bool IsSet(Key k) { return k < Key::Count && g_set[(int)k] && g_value[(int)k] != Ini(k); }

void Clear(Key k) {
    if (k >= Key::Count || !g_set[(int)k]) return;
    g_set[(int)k] = false;
    EditCfg([&](Config& c) { RestoreIni(c, k); });
}

void ClearAll() {
    for (int i = 0; i < kCount; ++i) Clear((Key)i);
}

bool AnySet() {
    for (int i = 0; i < kCount; ++i)
        if (IsSet((Key)i)) return true;
    return false;
}

void PlaceHud(int right, int up) {
    int position = hud::Custom;
    for (int i = 0; i < hud::Custom; ++i)
        if (hud::kPlaces[i].right == (float)right && hud::kPlaces[i].up == (float)up) position = i;
    if (position == hud::Custom) {
        Set(Key::HudHorizontal, right);
        Set(Key::HudVertical, up);
    } else {
        Clear(Key::HudHorizontal);
        Clear(Key::HudVertical);
    }
    Set(Key::HudPosition, position);
}

const char* Section(Key k) {
    switch (k) {
        case Key::GazeHold:
        case Key::FocusOffsetX:
        case Key::FocusOffsetY:
        case Key::FixedOffsetX:
        case Key::FixedOffsetY:
        case Key::FocusSharpening:
        case Key::FocusSharpeningFilter:
        case Key::FocusSharpeningStrength:
        case Key::MirrorsHalf: return "quad";
        case Key::FourViews:
        case Key::SunEffects:
        case Key::Reflections:
        case Key::TaaFix: return "debug";
        case Key::HudDetails:
        case Key::HudPosition:
        case Key::HudHorizontal:
        case Key::HudVertical:
        case Key::HudDistance:
        case Key::HudGazeFade:
        case Key::HudScale: return "fps_hud";
        case Key::PanelSize: return "panel";
        case Key::FramegenMode:
        case Key::FramegenBelow:
        case Key::FramegenFlow: return "framegen";
        default: return "dlaa";
    }
}

const char* IniKey(Key k) {
    switch (k) {
        case Key::GazeHold: return "gaze_hold_s";
        case Key::FocusOffsetX: return "horizontal_focus_offset";
        case Key::FocusOffsetY: return "vertical_focus_offset";
        case Key::FixedOffsetX: return "horizontal_fixed_offset";
        case Key::FixedOffsetY: return "vertical_fixed_offset";
        case Key::Preset: return "preset";
        case Key::OuterPreset: return "outer_preset";
        case Key::FocusPreset: return "focus_preset";
        case Key::RenderScale: return "render_scale";
        case Key::OuterRenderScale: return "outer_render_scale";
        case Key::FocusRenderScale: return "focus_render_scale";
        case Key::FsrSharpness: return "fsr_sharpness";
        case Key::HudDetails: return "details";
        case Key::HudPosition: return "position";
        case Key::HudHorizontal: return "horizontal_deg";
        case Key::HudVertical: return "vertical_deg";
        case Key::HudDistance: return "distance_m";
        case Key::HudGazeFade: return "gaze_fade";
        case Key::HudScale: return "scale";
        case Key::PanelSize: return "width_m";
        case Key::FramegenMode: return "mode";
        case Key::FramegenBelow: return "auto_below_percent";
        case Key::FramegenFlow: return "optical_flow";
        case Key::FocusSharpening: return "focus_sharpening";
        case Key::FocusSharpeningFilter: return "focus_sharpening_filter";
        case Key::FocusSharpeningStrength: return "focus_sharpening_strength";
        case Key::FourViews: return "mvr_four_views";
        case Key::MirrorsHalf: return "mirrors_every";
        case Key::DisplaysAfterDlss: return "displays_after_dlss";
        case Key::SunEffects: return "sun_effects";
        case Key::Reflections: return "bonnet_from_outer";
        case Key::TaaFix: return "taa_views";
        case Key::MipBias: return "mip_bias";
        default: return "";
    }
}

std::string IniText(Key k, int v) {
    char b[32];
    switch (k) {
        case Key::GazeHold: snprintf(b, sizeof(b), "%.1f", v / 10.0); break;
        case Key::Preset:
        case Key::OuterPreset:
        case Key::FocusPreset:
            if (v <= 0) return "default";
            snprintf(b, sizeof(b), "%c", 'a' + v - 1);
            break;
        case Key::HudDetails:
        case Key::HudGazeFade:
        case Key::FramegenFlow:
        case Key::FocusSharpening:
        case Key::DisplaysAfterDlss:
        case Key::SunEffects:
        case Key::Reflections:
        case Key::TaaFix:
        case Key::MipBias: return v ? "1" : "0";
        case Key::FourViews: return v ? "3" : "0";
        case Key::MirrorsHalf: return v ? "2" : "1";
        case Key::HudHorizontal:
        case Key::HudVertical:
        case Key::FramegenBelow: snprintf(b, sizeof(b), "%d", v); break;
        case Key::PanelSize: snprintf(b, sizeof(b), "%.3f", presets::kPanelWidthM * v / 100.0f); break;
        case Key::FramegenMode: return kFramegenModeNames[std::clamp(v, 0, (int)FramegenMode::Repeat)];
        case Key::FocusSharpeningFilter: return kSharpeningFilterNames[std::clamp(v, 0, (int)SharpeningFilter::Fxaa2Cas)];
        case Key::HudPosition: return hud::kPositionNames[std::clamp(v, 0, (int)hud::kPositions - 1)];
        default: snprintf(b, sizeof(b), "%.2f", v / 100.0); break;  // percent values
    }
    return b;
}

bool Apply(Config& c) {
    bool any = false;
    for (int i = 0; i < kCount; ++i) {
        if (!g_set[i]) continue;
        if (g_value[i] == From(c, (Key)i)) {
            g_set[i] = false;  // the ini has it now
            continue;
        }
        To(c, (Key)i, g_value[i]);
        any = true;
    }
    return any;
}

}  // namespace qvfr::livecfg
