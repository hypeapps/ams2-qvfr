// The game's own VR graphics settings (Documents\Automobilista 2\graphicsconfigopenvrdx11.xml, read by the game at its
// start): the anti-aliasing there, since DLSS and FSR replace the game's TAA and need TAA on with MSAA off, and the
// switch to TAA that the DLSS page offers.
#pragma once

#include <filesystem>
#include <string>

namespace qvfr::config {

// The file the game reads in VR (empty when Windows gives no Documents folder).
std::filesystem::path GameGraphicsFile();

struct GameAa {
    bool found = false;  // both values are there
    int msaa = -1;       // antialias: 0 off, 1 MSAA Low, 2 Medium, 3 High
    int taa = -1;        // temporalantialiasenabled: 0 off, 1 on
    bool Taa() const { return found && msaa == 0 && taa == 1; }  // what DLSS and FSR need
};

// The two values from the file's text (antialias="3") or from the proxy's Game settings line (antialias=3, ...).
GameAa ParseGameAa(const std::string& text);
GameAa ReadGameAa(const std::filesystem::path& file);

// Sets TAA on and MSAA off in `file`, changing only those two values; the file as it was goes into `backupDir` first.
// Empty on success, else what failed (the file is then unchanged).
std::string SetGameTaa(const std::filesystem::path& file, const std::filesystem::path& backupDir);

}  // namespace qvfr::config
