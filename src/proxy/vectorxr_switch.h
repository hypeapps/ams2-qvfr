// VectorXR's own master switch ("VectorXR Enabled" in its app). While it is off, VectorXR's OpenXR layer stays
// registered and loads into the game, but only passes the calls on. The mod reads VectorXR's settings, never writes them.
#pragma once

#include <filesystem>

namespace qvfr::vectorxr {

// Unknown: no settings file, not readable, or not in the format known here. It counts as on.
enum class Switch { On, Off, Unknown };

// Where VectorXR's layer looks: VECTORXR_CONFIG_PATH, else %LOCALAPPDATA%\VectorXR\config\settings.json.
std::filesystem::path SettingsFile();

// Only the master switch: applications[].enabled does not turn VectorXR off for a game.
Switch ReadSwitch(const std::filesystem::path& settings);

// The switch while the game runs. VectorXR's layer follows it live, too.
class LiveSwitch {
public:
    // Reads the file again only when its write time changed. A file that cannot be read now (its app saves it) leaves
    // the last known state, on before the first one.
    bool On(const std::filesystem::path& settings);

private:
    Switch last_ = Switch::Unknown;
    unsigned long long time_ = 0;  // of the file `last_` is from
};

}  // namespace qvfr::vectorxr
