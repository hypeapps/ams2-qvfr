// Updates of the mod from its GitHub releases (hypeapps/ams2-qvfr), run by the settings GUI.
//
// 1. Check: GitHub's API lists the releases (nothing else is sent); the newest one this version may update to is the
//    highest tag v<version> with the zip ams2-qvfr-<version>.zip and the SHA-256 GitHub gives for it.
// 2. Download into x64\qvfr\update\, from the repository's release downloads only: exactly the zip's size, then its
//    SHA-256 checked.
// 3. Windows' own tar.exe unpacks it into update\staged; every file must lie under x64\ and the proxy and the GUI must
//    be there.
// 4. Each file of the zip replaces the game folder's; the one it replaces moves into update\backup-<old version>\ first
//    (the running GUI too: a running exe can be moved). qvfr.ini, profiles\, logs\, backup\ and update\ are never touched. If a
//    step fails, every file goes back as it was.
// 5. The GUI starts again as the new one; its next start clears update\ but the newest backup.
// 6. Go back puts the backup in place the same way, the release in place into its own backup, so it can be undone too.
#pragma once

#include <filesystem>
#include <functional>
#include <string>

namespace qvfr::config {

// This GUI's version ("0.6.0", "0.6.0-alpha3"; CMake's project version and QVFR_VERSION_LABEL).
const char* CurrentVersion();
// A diagnostic build is no release and does not look for updates.
bool UpdatesAvailableInThisBuild();

// "0.6.0", "0.6.0-alpha3", "v0.6.0": numbers, then an optional label after '-'. False for anything else.
bool ValidVersion(const std::string& version);
// <0, 0, >0. Numbers first; then a version without a label comes after the same numbers with one; labels compare by
// their letters, then their number ("alpha" < "alpha2" < "alpha3" < "beta").
int CompareVersions(const std::string& a, const std::string& b);
bool PreRelease(const std::string& version);  // it has a label

struct Release {
    std::string version;         // the tag without its v
    std::string page;            // the release's page on GitHub
    std::string zipUrl, sha256;  // the zip's download and its SHA-256 (lowercase hex)
    unsigned long long size = 0;
};

// The newest release in GitHub's releases JSON that `current` may update to: not a draft, with its zip and the zip's
// SHA-256. Pre-releases (a label in the tag, or marked so on GitHub) only with `preReleases`, whatever `current` is.
// False when none is newer than `current` (or the JSON is not a releases list).
bool NewestRelease(const std::string& json, const std::string& current, bool preReleases, Release& out);

// GETs the releases list (WinHTTP). False with `error` set on failure.
bool FetchReleases(std::string& body, std::string& error);

// The repository's release downloads (a zip's URL) and release pages (what the GUI may open), over HTTPS.
bool TrustedDownload(const std::string& url);
bool TrustedPage(const std::string& url);

struct InstallResult {
    bool ok = false;
    std::string error;
    int files = 0;  // files put in place (an install) or back (going back)
};

// The whole update into the game folder of `modDir` (x64\qvfr): download, checks, install. `progress` gets the bytes
// downloaded so far (from this thread). `oldVersion` names the backup.
InstallResult InstallRelease(const std::filesystem::path& modDir, const Release& release, const std::string& oldVersion,
                             const std::function<void(unsigned long long)>& progress);
// Steps 3 and 4 for a zip already downloaded and checked.
InstallResult InstallZip(const std::filesystem::path& modDir, const std::filesystem::path& zip, const std::string& oldVersion);

// The backup the last install (or going back) left: the newest update\backup-*\ with its list of files.
struct Backup {
    std::filesystem::path dir;
    std::string version;
};
bool FindBackup(const std::filesystem::path& modDir, Backup& backup);
// Puts `backup` back: its files in place, the files the install added removed, the release in place into
// update\backup-<currentVersion>\.
InstallResult RestoreBackup(const std::filesystem::path& modDir, const Backup& backup, const std::string& currentVersion);

// At a start: update\ emptied but the newest backup.
void CleanUpdateFolder(const std::filesystem::path& modDir);

}  // namespace qvfr::config
