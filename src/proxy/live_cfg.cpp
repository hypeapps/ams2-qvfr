// The settings panel's values over qvfr.ini: see live_cfg.h.
#include "live_cfg.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "common.h"
#include "fps_hud_data.h"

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
        case Key::HudGazeFade: return c.fpsHud.gazeFade ? 1 : 0;
        case Key::HudScale: return Round(c.fpsHud.scale * 100.0f);
        case Key::FramegenMode: return (int)c.framegenMode;
        case Key::FramegenBelow: return c.framegenBelowPercent;
        case Key::FramegenFlow: return c.framegenFlow ? 1 : 0;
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
        case Key::HudGazeFade: c.fpsHud.gazeFade = v != 0; break;
        case Key::HudScale: c.fpsHud.scale = std::clamp(v, 50, 200) / 100.0f; break;
        case Key::FramegenMode: c.framegenMode = (FramegenMode)std::clamp(v, 0, (int)FramegenMode::Repeat); break;
        case Key::FramegenBelow: c.framegenBelowPercent = std::clamp(v, 50, 98); break;
        case Key::FramegenFlow: c.framegenFlow = v != 0; break;
        default: break;
    }
}

}  // namespace

bool RenderScalesLive(const Config& c) { return c.dlaa && (c.dlaaSr || c.quadMode == QuadMode::Quad); }

bool Upscales(float outer, float focus) { return std::min(outer, focus) < 0.995f; }

int Get(Key k) { return From(Cfg(), k); }
int Ini(Key k) { return From(IniCfg(), k); }

void Set(Key k, int value) {
    if (k >= Key::Count) return;
    g_set[(int)k] = value != Ini(k);  // back at the ini's value: nothing over the ini
    g_value[(int)k] = value;
    EditCfg([&](Config& c) { To(c, k, value); });
}

bool IsSet(Key k) { return k < Key::Count && g_set[(int)k] && g_value[(int)k] != Ini(k); }

void Clear(Key k) {
    if (k >= Key::Count || !g_set[(int)k]) return;
    g_set[(int)k] = false;
    const int ini = Ini(k);
    EditCfg([&](Config& c) { To(c, k, ini); });
}

void ClearAll() {
    for (int i = 0; i < kCount; ++i) Clear((Key)i);
}

bool AnySet() {
    for (int i = 0; i < kCount; ++i)
        if (IsSet((Key)i)) return true;
    return false;
}

const char* Section(Key k) {
    switch (k) {
        case Key::GazeHold:
        case Key::FocusOffsetX:
        case Key::FocusOffsetY:
        case Key::FixedOffsetX:
        case Key::FixedOffsetY: return "quad";
        case Key::HudDetails:
        case Key::HudPosition:
        case Key::HudGazeFade:
        case Key::HudScale: return "fps_hud";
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
        case Key::HudGazeFade: return "gaze_fade";
        case Key::HudScale: return "scale";
        case Key::FramegenMode: return "mode";
        case Key::FramegenBelow: return "auto_below_percent";
        case Key::FramegenFlow: return "optical_flow";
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
        case Key::FramegenFlow: return v ? "1" : "0";
        case Key::FramegenBelow: snprintf(b, sizeof(b), "%d", v); break;
        case Key::FramegenMode: return kFramegenModeNames[std::clamp(v, 0, (int)FramegenMode::Repeat)];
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
