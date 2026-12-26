// Profiles: whole qvfr.ini files under names in x64\qvfr\profiles\. qvfr.ini stays the file the game reads and the
// settings app and the headset panel write; [profile] name in it says which profile it is, and that profile's file
// follows it. The VR API and its options ([runtime]) and the update check's choices ([update]) belong to the install: using a profile
// keeps them.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "ini_file.h"

namespace qvfr::config {

// Names are UTF-8. Without the spaces around it.
std::string TrimName(const std::string& name);
// Why the name cannot be a file's name, "" when it can.
std::string ProfileNameProblem(const std::string& name);
// The same name to Windows (upper and lower case are one file).
bool SameProfile(const std::string& a, const std::string& b);

std::filesystem::path ProfileFile(const std::filesystem::path& dir, const std::string& name);
// The profiles in the folder, sorted by name.
std::vector<std::string> ListProfiles(const std::filesystem::path& dir);
// "Default", or "Default 2" and on when the folder has that one.
std::string FreeProfileName(const std::filesystem::path& dir);

// [profile] name, "" when it is missing or no valid name.
std::string ActiveProfile(const IniFile& ini);

// Each returns "" or why it failed (nothing changed then).
std::string StoreProfile(const std::filesystem::path& dir, const std::string& name, const IniFile& ini);
// `ini` becomes the profile, but for the install's own keys.
std::string UseProfile(const std::filesystem::path& dir, const std::string& name, IniFile& ini);
std::string RenameProfile(const std::filesystem::path& dir, const std::string& from, const std::string& to);
std::string DeleteProfile(const std::filesystem::path& dir, const std::string& name);

// What tells the profiles apart in the list: "Quad views balanced, DLSS, frame generation".
std::string ProfileSummary(const IniFile& ini);

}  // namespace qvfr::config
