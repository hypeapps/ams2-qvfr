// The settings panel's keys and mouse away from the game. AMS2 reads the keyboard through DirectInput 8 (and a
// low-level keyboard hook gets no keys in it), so the proxy hooks the devices' GetDeviceState and GetDeviceData in
// dinput8.dll and takes the panel's keys out of what the game gets: with the panel open the arrows, Enter (also the
// keypad's) and Esc, and always the hotkey's key while its modifier is held. A key the game lost at its press stays
// away from it until its release (so Esc that closes the panel does not reach the game), and a key held when the panel
// opens reads as released. The panel itself polls the keys (GetAsyncKeyState). Wheels pass unchanged.
// The mouse while the panel is open: the game's DirectInput mouse reads as still, and the game window's mouse messages
// (also WM_INPUT of the mouse) do not reach the game; the cursor stays clipped to the game window and goes back to its
// centre every frame, so a click cannot land on another window. The panel gets the movement from the reads the game
// makes (DirectInput, WM_INPUT), or from the cursor when the game makes none, the left button and the mouse wheel.
#pragma once

namespace qvfr::panelinput {

// Once, render thread: the hooks (MinHook, hooks.h). False: not hooked (logged); the game then gets the keys too.
bool Start();
// Render thread, every frame: the panel's state for the hooks; opening and closing also take and give back the mouse.
void SetOpen(bool open);
void SetHotkey(int modVk, int keyVk);
// The performance overlay's hotkey (fps_hud.h): its key also stays away from the game while its modifier is held.
void SetOverlayHotkey(int modVk, int keyVk);

// Render thread, every frame while open: the mouse's movement since the last call (mouse counts, about a pixel each),
// the wheel's notches (+ away from the hand) and whether the left button is down.
struct Mouse {
    float dx = 0, dy = 0, wheel = 0;
    bool left = false;
};
Mouse TakeMouse();

}  // namespace qvfr::panelinput
