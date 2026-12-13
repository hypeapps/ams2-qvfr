// The settings panel's values over qvfr.ini for live settings outside DLSS5 (those are nr.h's knobs): set from the
// panel, they change the live settings at once (EditCfg, common.h) and stay over a reloaded ini until the panel saves
// them to the ini or puts them back. Values are integers as the panel steps them: gaze_hold_s in tenths of a second,
// the focus offsets and the DLSS render scales, FSR's sharpening and the overlay's size in percent, the DLSS presets as Config keeps them
// (0 = default, 6 = F, 10 = J ...), the overlay's position as hud::Position, frame generation's mode as FramegenMode. Render
// thread.
#pragma once

#include <string>

namespace qvfr {
struct Config;
}

namespace qvfr::livecfg {

enum class Key {
    GazeHold, FocusOffsetX, FocusOffsetY, FixedOffsetX, FixedOffsetY,
    Preset, OuterPreset, FocusPreset, RenderScale, OuterRenderScale, FocusRenderScale, FsrSharpness,
    HudDetails, HudPosition, HudGazeFade, HudScale,
    FramegenMode, FramegenBelow, FramegenFlow,
    Count
};

int Get(Key k);  // the value now
int Ini(Key k);  // the ini's
void Set(Key k, int value);
bool IsSet(Key k);  // set over the ini
void Clear(Key k);  // back to the ini
void ClearAll();
bool AnySet();
// The key in qvfr.ini and a value as the ini writes it (common.cpp reads it back to the same value).
const char* Section(Key k);
const char* IniKey(Key k);
std::string IniText(Key k, int value);
// The DLSS render scales change while the game runs: in quad views in any game started with DLSS (with mode=dlaa the
// first one below 1 turns DLSS SR on, quad.cpp), in stereo only in one started with mode=dlss (SR's hooks must be in
// before the game makes its targets).
bool RenderScalesLive(const Config& c);
// Some view renders below its size at these scales (the settings app's limit for DLAA).
bool Upscales(float outer, float focus);
// ReloadConfig: the values set over the freshly read ini. True: some were.
bool Apply(Config& c);

}  // namespace qvfr::livecfg
