// The settings panel in the headset: the mod's live settings in tabs (Rendering: MVR, DLSS and DLSS5 on or off, DLSS's
// models and render scales, with what this session runs and a preview of the quad views, without DLSS and FSR while the
// game runs without its TAA; Eye tracking: following the gaze, showing it, the focus area's shift and edge; Sharpening:
// the filter on the focus image; DLSS5, only while it is on: the NR options as in other DLSS5 mods and the measured
// cost of the last second; Overlays: the performance overlay's options, place and hotkey, and this panel's size).
// [panel] modifier + key (right Ctrl + F2) opens and closes it. While it is open the arrow keys choose a row and change
// it (Up past the first row reaches the tabs, Down past the last the Save, Restore and Close buttons), Enter switches
// toggles and presses buttons, Esc closes it, and the mouse points and clicks (its pointer drawn in the picture) and
// drags the panel by its top bar (until the game ends; not saved); the game gets neither these keys nor the mouse
// (panel_input.h). The picture (panel_ui.h) goes to an overlay of the backend's IVROverlay (SteamVR, or OpenComposite
// on path=openxr, which makes it a quad layer), placed in the seated space like the game's HUD, so the game's image
// stays as it is. Changes are live for the session (nr.h knobs, live_cfg.h values, quad switches) until "Save to
// qvfr.ini" (the changed options into the ini, comments kept) or "Restore". Render thread only; a fault turns the panel
// off for the session (logged), nothing else.
#pragma once

#include <openvr.h>  // 0.9.12

namespace qvfr::panel {

// Every Submit, before the real one: the hotkey, keys and mouse, and with the panel open its picture and overlay (once
// per frame, at the right eye).
void OnSubmit(vr::EVREye eye);
void Shutdown();  // VR_Shutdown: the overlay and the picture go (before gpu::Release)

}  // namespace qvfr::panel
