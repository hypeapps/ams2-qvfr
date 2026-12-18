// The mod's status lines on the launcher's cards (settings.json "text" entries with "status": true; status.json beside
// the mod's DLL, mod_status.hpp), and the answer to the core's overlay badge. The texts are plain functions (tested by
// qvfr_sqvfr_mod_test); the file is written only on the mod's own thread.
#pragma once

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "settings.h"

namespace sqvfr_mod {

constexpr const char* kStateKey = "state";                // the Rendering card
constexpr const char* kUpscalingStateKey = "upscaling_state";  // the Upscaling card
constexpr size_t kStatusMax = 160;                        // the launcher shows this much of a line

// "19:21", local time.
std::string ClockNow();

// The Rendering card's line.
std::string StateStarting(const std::string& clock);
std::string StateOn(const std::string& clock, unsigned outerW, unsigned outerH, unsigned focusW, unsigned focusH,
                    const char* multiView);
std::string StateOlderProxy();
std::string StateWithoutQvfr(const std::string& clock);
std::string StateNewGameBuild(const std::string& clock);
std::string StateUnusableLayout(const std::string& clock);
std::string StateStopped(const std::string& clock);
// The Upscaling card's line: the card's values, and what the render library found on the track. `fsrFilesMissing`:
// AMD's DLLs are neither beside the mod nor in Sim-QVFR's folder.
std::string UpscalingStatus(const Upscaling& u, bool gameTaaMissing, bool dlss5ModelMissing,
                            bool fsrFilesMissing = false);

// The render library's multi-view state (quad::MultiView: 0 off, 1 NVIDIA, 2 instancing, 3 stopped) as the core's
// SQVFR_MULTI_VIEW_*; a frame with no focus views made (outer alone) is the eyes alone while multi-view is set.
int MultiViewAnswer(bool started, int libraryState, bool outerAlone);
// For the Rendering card's line: "MVR (NVIDIA)", "MVR (instancing)", "MVR off", "MVR stopped (see the log)".
const char* MultiViewName(int libraryState);

// The render library's logs to remove from its folder so that `keep` stay with the one this start opens: the oldest
// qvfr_<date>_<time>_<exe>.log names (sorted by name).
std::vector<std::string> OldLogs(std::vector<std::string> names, size_t keep);

// Lines set from any thread, written by Flush on the mod's thread (a file write per changed line set).
class StatusLines {
public:
    void Set(const char* key, std::string text);
    // True when something was written; false when nothing changed or the file couldn't be written.
    bool Flush();

private:
    std::mutex m_, flushM_;
    std::map<std::string, std::string> pending_, written_;
};

}  // namespace sqvfr_mod
