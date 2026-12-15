// The proxy's side of the settings: reads qvfr.ini into the render library's Config (common.h), reloads its live
// settings while the game runs, and steps the test scenarios of the test hotkey.
#pragma once

#include "common.h"

#include <functional>

namespace qvfr {

// The settings panel (panel.cpp): the live settings as qvfr.ini has them (without the panel's session values), and a
// change of the live settings, which the modules take as from a live reload. Render thread.
const Config& IniCfg();
void EditCfg(const std::function<void(Config&)>& edit);
void LoadConfig();                    // creates a default qvfr.ini if it does not exist
// Render thread, every frame: at most once a second checks the ini date; a changed file updates the live settings
// (listed at the end of the default ini) and logs the ones that need a restart. True when it reloaded. now: check at
// once (the settings panel after it saved).
bool ReloadConfig(bool now = false);
// Render thread, every frame after ReloadConfig: the test hotkey ([debug] test_key) steps the test scenario.
// `beforeChange` (may be null) runs first with the scenario that ends, so its stats window closes at the change.
void TestScenarioFrame(void (*beforeChange)(int step, const char* name));
int TestScenarioCount();
const char* TestScenarioName();  // the current scenario's
// The current test scenario's step and its quad switches ("name=value,..." with the names of the [benchmark] sequence
// switches; "" none). quad.cpp sets them at the next frame and puts the previous values back when the step changes.
int TestScenarioStep();
const char* TestScenarioSwitches();

}  // namespace qvfr
