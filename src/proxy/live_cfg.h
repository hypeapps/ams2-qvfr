// The settings panel's values over qvfr.ini for live settings outside DLSS5 (those are nr.h's knobs): set from the
// panel, they change the live settings at once (EditCfg, common.h) and stay over a reloaded ini until the panel saves
// them to the ini or puts them back. Values are integers as the panel steps them: gaze_hold_s in tenths of a second,
// the focus offsets and the DLSS render scales, FSR's sharpening, the overlay's size and the panel's in percent, the DLSS
// presets as Config keeps them (0 = default, 6 = F, 10 = J ...), the overlay's position as hud::Position, its angles in
// degrees and its distance in centimetres, frame generation's mode as FramegenMode, the sharpening's filter
// as SharpeningFilter. Render thread.
#pragma once

#include <string>

namespace qvfr {
struct Config;
}

namespace qvfr::livecfg {

enum class Key {
    GazeHold, FocusOffsetX, FocusOffsetY, FixedOffsetX, FixedOffsetY,
    Preset, OuterPreset, FocusPreset, RenderScale, OuterRenderScale, FocusRenderScale, FsrSharpness,
    HudDetails, HudPosition, HudHorizontal, HudVertical, HudDistance, HudGazeFade, HudScale,
    PanelSize,
    FramegenMode, FramegenBelow, FramegenFlow,
    FocusSharpening, FocusSharpeningFilter, FocusSharpeningStrength,
    FourViews, MirrorsHalf, DisplaysAfterDlss, SunEffects, Reflections, TaaFix, MipBias,
    Count
};

int Get(Key k);  // the value now
int Ini(Key k);  // the ini's
void Set(Key k, int value);
bool IsSet(Key k);  // set over the ini
void Clear(Key k);  // back to the ini
void ClearAll();
bool AnySet();
// The performance overlay's centre, degrees right and up from straight ahead: one of the named places when it is there,
// else position=custom with HudHorizontal and HudVertical (which only hold then).
void PlaceHud(int right, int up);
// The key in qvfr.ini and a value as the ini writes it (common.cpp reads it back to the same value).
const char* Section(Key k);
const char* IniKey(Key k);
std::string IniText(Key k, int value);
// ReloadConfig: the values set over the freshly read ini. True: some were.
bool Apply(Config& c);

}  // namespace qvfr::livecfg
