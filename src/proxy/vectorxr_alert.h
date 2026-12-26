// The message box at game start when VectorXR's OpenXR layer is on: only information, the mod never changes VectorXR.
#pragma once

#include <windows.h>

namespace qvfr::vectorxr {

// Shows the box on its own thread, so the game never waits for it. "Don't show this again" sets [runtime]
// vectorxr_alert=0 in qvfr.ini.
void ShowAlert(HMODULE self);

}  // namespace qvfr::vectorxr
