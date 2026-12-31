// qvfr_config --selftest <dir>: the ini, settings, log, file and update code without a window (run by the agent after a build).

#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <tuple>

#include "files.h"
#include "game_settings.h"
#include "ini_file.h"
#include "log_reader.h"
#include "profiles.h"
#include "settings.h"
#include "update.h"

namespace fs = std::filesystem;
using namespace qvfr::config;
namespace hud = qvfr::hud;

namespace {

int g_fail = 0;

bool Expect(bool ok, const char* what) {
    printf("%s %s\n", ok ? "  ok  " : "  FAIL", what);
    if (!ok) ++g_fail;
    return ok;
}

bool Near(float a, float b) { return a > b - 1e-4f && a < b + 1e-4f; }

int CountComments(const std::string& t) {
    int n = 0;
    size_t p = 0;
    while ((p = t.find("\n;", p)) != std::string::npos) ++n, ++p;
    return n;
}

void Write(const fs::path& p, const std::string& text) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream o(p, std::ios::binary);
    o << text;
}

std::string Read(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// A zip of `entries` in `folder` (its x64\, as the release zip has it) by Windows' tar.exe.
bool Zip(const fs::path& folder, const fs::path& zip, const wchar_t* entries = L"x64") {
    wchar_t system[MAX_PATH] = {};
    GetSystemDirectoryW(system, MAX_PATH);
    const fs::path tar = fs::path(system) / L"tar.exe";
    std::wstring cmd = L"\"" + tar.wstring() + L"\" -a -cf \"" + zip.wstring() + L"\" -C \"" + folder.wstring() + L"\" " + entries;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(tar.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return false;
    DWORD code = 1;
    WaitForSingleObject(pi.hProcess, 60000);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0;
}

// A releases list as GitHub's API gives it (the fields the GUI reads), newest first.
const char* kReleasesJson = R"([
  {"tag_name": "v0.9.0", "draft": true, "html_url": "https://github.com/hypeapps/ams2-qvfr/releases/tag/v0.9.0",
   "assets": [{"name": "ams2-qvfr-0.9.0.zip", "size": 10, "digest": "sha256:1111111111111111111111111111111111111111111111111111111111111111",
               "browser_download_url": "https://github.com/hypeapps/ams2-qvfr/releases/download/v0.9.0/ams2-qvfr-0.9.0.zip"}]},
  {"tag_name": "v0.8.0", "draft": false, "body": "Café 🏎 \"quoted\"",
   "assets": [{"name": "ams2-qvfr-0.8.0-diag.zip", "size": 10, "digest": "sha256:2222222222222222222222222222222222222222222222222222222222222222",
               "browser_download_url": "https://github.com/hypeapps/ams2-qvfr/releases/download/v0.8.0/ams2-qvfr-0.8.0-diag.zip"}]},
  {"tag_name": "v0.7.1", "draft": false,
   "assets": [{"name": "ams2-qvfr-0.7.1.zip", "size": 10, "digest": null,
               "browser_download_url": "https://github.com/hypeapps/ams2-qvfr/releases/download/v0.7.1/ams2-qvfr-0.7.1.zip"}]},
  {"tag_name": "v0.7.2", "draft": false,
   "assets": [{"name": "ams2-qvfr-0.7.2.zip", "size": 10, "digest": "sha256:3333333333333333333333333333333333333333333333333333333333333333",
               "browser_download_url": "https://github.com/someone/else/releases/download/v0.7.2/ams2-qvfr-0.7.2.zip"}]},
  {"tag_name": "v0.7.0-alpha2", "draft": false, "prerelease": true,
   "assets": [{"name": "ams2-qvfr-0.7.0-alpha2.zip", "size": 20, "digest": "sha256:4444444444444444444444444444444444444444444444444444444444444444",
               "browser_download_url": "https://github.com/hypeapps/ams2-qvfr/releases/download/v0.7.0-alpha2/ams2-qvfr-0.7.0-alpha2.zip"}]},
  {"tag_name": "v0.6.2", "draft": false, "prerelease": true,
   "assets": [{"name": "ams2-qvfr-0.6.2.zip", "size": 30, "digest": "sha256:5555555555555555555555555555555555555555555555555555555555555555",
               "browser_download_url": "https://github.com/hypeapps/ams2-qvfr/releases/download/v0.6.2/ams2-qvfr-0.6.2.zip"}]},
  {"tag_name": "v0.6.1", "draft": false, "html_url": "https://github.com/hypeapps/ams2-qvfr/releases/tag/v0.6.1",
   "assets": [{"name": "ams2-qvfr-0.6.1.zip", "size": 43224841, "digest": "sha256:f5ad918d5737fad85d31f3e9d7f02431bf7845bd6cf20b91d4a812a333131904",
               "browser_download_url": "https://github.com/hypeapps/ams2-qvfr/releases/download/v0.6.1/ams2-qvfr-0.6.1.zip"}]},
  {"tag_name": "v0.6.0-alpha3", "draft": false, "assets": []}
])";

void TestUpdates(const fs::path& dir, const fs::path& mod) {
    Expect(ValidVersion("0.6.0") && ValidVersion("v0.6.0-alpha3") && !ValidVersion("dev") && !ValidVersion("0.6.") &&
               !ValidVersion("0.6.0-") && !ValidVersion("0.6.0-al pha"),
           "versions: valid ones and not");
    Expect(CompareVersions("0.6.0-alpha3", "0.6.0") < 0 && CompareVersions("0.6.0-alpha", "0.6.0-alpha2") < 0 &&
               CompareVersions("0.6.0-alpha3", "0.6.0-alpha2") > 0 && CompareVersions("0.6.0-alpha9", "0.6.0-beta") < 0 &&
               CompareVersions("0.6.0", "0.7.0-alpha1") < 0 && CompareVersions("v0.6.0", "0.6.0") == 0 &&
               CompareVersions("0.10.0", "0.9.0") > 0 && CompareVersions("0.6", "0.6.0") == 0,
           "versions: order with labels");

    Release r;
    Expect(NewestRelease(kReleasesJson, "0.6.0", false, r) && r.version == "0.6.1" && r.size == 43224841 &&
               r.sha256 == "f5ad918d5737fad85d31f3e9d7f02431bf7845bd6cf20b91d4a812a333131904" &&
               r.page == "https://github.com/hypeapps/ams2-qvfr/releases/tag/v0.6.1",
           "releases: the newest release with its zip (no draft, digest, other repository, name or pre-release)");
    Expect(NewestRelease(kReleasesJson, "0.6.0-alpha3", false, r) && r.version == "0.6.1",
           "releases: a pre-release gets only releases without the pre-release switch");
    Expect(!NewestRelease(kReleasesJson, "0.6.1", false, r),
           "releases: a version GitHub marks as a pre-release (no label in its tag) is one too");
    Expect(NewestRelease(kReleasesJson, "0.6.0-alpha3", true, r) && r.version == "0.7.0-alpha2" && r.page.empty() &&
               NewestRelease(kReleasesJson, "0.6.1", true, r) && r.version == "0.7.0-alpha2",
           "releases: pre-releases with the switch, from a release or a pre-release");
    Expect(!NewestRelease(kReleasesJson, "0.7.0-alpha2", true, r) && !NewestRelease(kReleasesJson, "0.7.0-alpha2", false, r),
           "releases: nothing newer");
    Expect(!NewestRelease("{\"message\": \"API rate limit exceeded\"}", "0.6.0", true, r) &&
               !NewestRelease("[{", "0.6.0", true, r),
           "releases: not a list");
    Expect(TrustedDownload("https://github.com/hypeapps/ams2-qvfr/releases/download/v0.6.0/ams2-qvfr-0.6.0.zip") &&
               !TrustedDownload("http://github.com/hypeapps/ams2-qvfr/releases/download/v0.6.0/a.zip") &&
               !TrustedDownload("https://github.com/hypeapps/ams2-qvfr/releases/download/../../x.zip") &&
               !TrustedDownload("https://github.com/hypeapps/ams2-qvfr/releases/download/v0.6.0/a.zip?x=1") &&
               !TrustedPage("https://github.com/hypeapps/ams2-qvfr/releases/tag/v1\" & calc"),
           "release addresses: only the repository's, plain");

    if (GameRunning()) {
        printf("  skip  install and Go back (the game is running)\n");
        return;
    }
    // The game folder as the earlier tests left it, plus the GUI and the player's ini.
    const fs::path x64 = dir / L"x64";
    Write(mod / L"qvfr_config.exe", "gui 1");
    Write(mod / L"qvfr.ini", "[quad]\npreset=quality\n");
    Write(mod / L"profiles" / L"Default.ini", "[quad]\npreset=quality\n");
    Write(mod / L"nvngx_dlssnr.dll", "player's model");
    const std::string proxy1 = Read(x64 / L"openvr_api.dll");
    // Version 2: another proxy and GUI, a new file, an ini (never installed).
    const fs::path pkg = dir / L"pkg", zip = dir / L"ams2-qvfr-0.7.0.zip";
    Write(pkg / L"x64" / L"openvr_api.dll", "MZ...ams2-qvfr openvr_api.dll proxy, build 2");
    Write(pkg / L"x64" / L"qvfr" / L"qvfr_config.exe", "gui 2");
    Write(pkg / L"x64" / L"qvfr" / L"new" / L"added.txt", "added");
    Write(pkg / L"x64" / L"qvfr" / L"qvfr.ini", "[quad]\npreset=performance\n");
    Write(pkg / L"x64" / L"qvfr" / L"profiles" / L"Default.ini", "[quad]\npreset=performance\n");
    if (!Expect(Zip(pkg, zip), "update: a test zip from tar.exe")) return;

    InstallResult res = InstallZip(mod, zip, "0.6.0");
    Expect(res.ok && res.files == 3, ("update: installed (" + res.error + ")").c_str());
    Expect(Read(x64 / L"openvr_api.dll") == "MZ...ams2-qvfr openvr_api.dll proxy, build 2" && Read(mod / L"qvfr_config.exe") == "gui 2" &&
               Read(mod / L"new" / L"added.txt") == "added",
           "update: the zip's files in place");
    Expect(Read(mod / L"profiles" / L"Default.ini") == "[quad]\npreset=quality\n", "update: the player's profiles stay");
    Expect(Read(mod / L"qvfr.ini") == "[quad]\npreset=quality\n" && Read(mod / L"nvngx_dlssnr.dll") == "player's model",
           "update: the player's ini and files stay");
    Backup b;
    Expect(FindBackup(mod, b) && b.version == "0.6.0" && Read(b.dir / L"x64" / L"openvr_api.dll") == proxy1 &&
               Read(b.dir / L"x64" / L"qvfr" / L"qvfr_config.exe") == "gui 1",
           "update: the replaced files in update\\backup-0.6.0");
    std::error_code ec;
    Expect(!fs::exists(mod / L"update" / L"staged", ec), "update: nothing left staged");

    res = RestoreBackup(mod, b, "0.7.0");
    Expect(res.ok, ("go back: done (" + res.error + ")").c_str());
    Expect(Read(x64 / L"openvr_api.dll") == proxy1 && Read(mod / L"qvfr_config.exe") == "gui 1" &&
               !fs::exists(mod / L"new" / L"added.txt", ec) && Read(mod / L"qvfr.ini") == "[quad]\npreset=quality\n",
           "go back: the old files back, the added one gone, the ini as it was");
    Backup back;
    Expect(FindBackup(mod, back) && back.version == "0.7.0" && !fs::exists(b.dir, ec), "go back: 0.7.0 in its own backup");
    res = RestoreBackup(mod, back, "0.6.0");
    Expect(res.ok && Read(x64 / L"openvr_api.dll") == "MZ...ams2-qvfr openvr_api.dll proxy, build 2" &&
               Read(mod / L"new" / L"added.txt") == "added",
           "go back: undone the same way");

    // Leftovers of a download and an older backup go at the next start; the newest backup stays.
    Write(mod / L"update" / L"staged" / L"x64" / L"left.txt", "x");
    Write(mod / L"update" / L"ams2-qvfr-0.9.0.zip", "x");
    CleanUpdateFolder(mod);
    size_t entries = 0;
    for (const auto& e : fs::directory_iterator(mod / L"update", ec)) entries += e.is_directory(ec) || e.is_regular_file(ec);
    Expect(FindBackup(mod, back) && back.version == "0.6.0" && entries == 1, "update folder: only the newest backup left");

    // A zip with a file outside x64 changes nothing.
    Write(pkg / L"evil.txt", "x");
    const fs::path badZip = dir / L"bad.zip";
    Zip(pkg, badZip, L"x64 evil.txt");
    Write(mod / L"qvfr_config.exe", "gui 3");
    res = InstallZip(mod, badZip, "0.7.0");
    Expect(!res.ok && Read(mod / L"qvfr_config.exe") == "gui 3", ("update: a zip with a file outside x64 refused (" + res.error + ")").c_str());
}

// The game's graphicsconfigopenvrdx11.xml as the game writes it (CRLF), cut to the lines around its anti-aliasing.
const char* kGameXml =
    "<?xml version=\"1.0\"?>\r\n<Reflection>\r\n    <class name=\"GraphicConfigData\" base=\"BPersistent\">\r\n"
    "        <prop name=\"AntiAlias\" type=\"Fct\" />\r\n        <prop name=\"TemporalAntiAliasEnabled\" type=\"Fct\" />\r\n"
    "    </class>\r\n    <data class=\"GraphicConfigData\" id=\"0x426DA380\">\r\n"
    "        <prop name=\"FrameLatency\" framelatency=\"1\" />\r\n        <prop name=\"AntiAlias\" antialias=\"3\" />\r\n"
    "        <prop name=\"TemporalAntiAliasEnabled\" temporalantialiasenabled=\"0\" />\r\n"
    "        <prop name=\"SMAAFXAA\" smaafxaa=\"0\" />\r\n    </data>\r\n</Reflection>\r\n";

void TestGameSettings(const fs::path& dir) {
    GameAa a = ParseGameAa(kGameXml);
    Expect(a.found && a.msaa == 3 && a.taa == 0 && !a.Taa(), "game settings: MSAA High and TAA off from the file");
    a = ParseGameAa("antialias=0, temporalantialiasenabled=1 in graphicsconfigopenvrdx11.xml (the game's TAA itself: the Game TAA line)");
    Expect(a.found && a.Taa(), "game settings: TAA from the log's Game settings line");
    Expect(!ParseGameAa("graphicsconfigopenvrdx11.xml not found or without anti-aliasing settings").found &&
               !ParseGameAa("antialias=, temporalantialiasenabled=").found,
           "game settings: none in a line without them");

    const fs::path file = dir / L"Documents" / L"graphicsconfigopenvrdx11.xml", backup = dir / L"x64" / L"qvfr" / L"backup";
    Write(file, kGameXml);
    std::string error = SetGameTaa(file, backup);
    std::string want = kGameXml;
    want.replace(want.find("antialias=\"3\"") + 11, 1, "0");
    want.replace(want.find("temporalantialiasenabled=\"0\"") + 26, 1, "1");
    Expect(error.empty() && Read(file) == want && ReadGameAa(file).Taa(),
           ("Switch to TAA: only the two values change (" + error + ")").c_str());
    Expect(Read(backup / L"graphicsconfigopenvrdx11.xml") == kGameXml, "Switch to TAA: the file as it was in x64\\qvfr\\backup");
    Write(backup / L"graphicsconfigopenvrdx11.xml", "kept");
    Expect(SetGameTaa(file, backup).empty() && Read(backup / L"graphicsconfigopenvrdx11.xml") == "kept",
           "Switch to TAA: nothing to do on TAA (no new backup)");

    Write(file, kGameXml);
    SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_READONLY);
    error = SetGameTaa(file, backup);
    SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_NORMAL);
    Expect(!error.empty() && Read(file) == kGameXml, ("Switch to TAA: a read-only file stays (" + error + ")").c_str());
    Write(file, "<Reflection></Reflection>");
    error = SetGameTaa(file, backup);
    Expect(!error.empty() && Read(file) == "<Reflection></Reflection>", ("Switch to TAA: a file without the values stays (" + error + ")").c_str());
    error = SetGameTaa(dir / L"missing.xml", backup);
    Expect(!error.empty() && !ReadGameAa(dir / L"missing.xml").found, ("Switch to TAA: no file (" + error + ")").c_str());
}

void TestProfiles(const fs::path& dir) {
    const fs::path folder = dir / L"profiles";
    Expect(ListProfiles(folder).empty() && FreeProfileName(folder) == "Default", "profiles: none without the folder");

    Expect(ProfileNameProblem("Wy\xC5\x9B" "cig 24h, 60 aut").empty() && !ProfileNameProblem("").empty() &&
               !ProfileNameProblem("..\\qvfr").empty() && !ProfileNameProblem("a/b").empty() && !ProfileNameProblem("..").empty() &&
               !ProfileNameProblem("nul").empty() && !ProfileNameProblem("Com1.old").empty() &&
               !ProfileNameProblem("bad \xFF").empty() && !ProfileNameProblem(std::string(41, 'a')).empty(),
           "profiles: names that cannot be files are refused");
    Expect(TrimName("  a b ") == "a b" && TrimName("  ").empty() && SameProfile("\xC5\x9A" "A", "\xC5\x9B" "a"),
           "profiles: names trimmed, case does not matter");

    IniFile ini;
    ini.LoadText(DefaultIniText());
    Expect(ActiveProfile(ini).empty(), "profiles: the default ini has none");
    ini.Set("profile", "name", "..\\..\\x");
    Expect(ActiveProfile(ini).empty(), "profiles: a path in the ini is no name");
    ini.Set("profile", "name", "Default");
    Expect(StoreProfile(folder, "Default", ini).empty() && FreeProfileName(folder) == "Default 2", "profiles: stored");

    // A second one from other settings; the VR API and the update choices change after it was stored.
    const std::string race = "Wy\xC5\x9B" "cig";
    IniFile other = ini;
    WritePreset(other, 2);
    WriteDlss(other, true);
    other.Set("panel", "key", "0x72");
    Expect(StoreProfile(folder, race, other).empty() && ListProfiles(folder) == std::vector<std::string>({"Default", race}),
           "profiles: listed by name");
    ini.Set("runtime", "path", "openvr");
    ini.Set("runtime", "vectorxr_alert", "0");
    ini.Set("update", "skip", "9.9.9");
    Expect(UseProfile(folder, race, ini).empty() && ActiveProfile(ini) == race && Read(ini).preset == 2 && Read(ini).dlss &&
               Read(ini).panelKey == 0x72,
           "profiles: use takes every setting");
    Expect(ini.GetOr("runtime", "path", "") == "openvr" && ini.GetOr("runtime", "vectorxr_alert", "") == "0" &&
               ini.GetOr("update", "skip", "") == "9.9.9",
           "profiles: use keeps [runtime] and the update choices");
    Expect(ProfileSummary(ini) == "Quad views performance, DLSS", "profiles: summary");
    Expect(StoreProfile(folder, race, ini).empty() && UseProfile(folder, "Default", ini).empty() && Read(ini).preset == 1 &&
               !Read(ini).dlss && ini.GetOr("runtime", "path", "") == "openvr",
           "profiles: back to the first");

    // An install without a skipped version does not take the one stored in a profile.
    IniFile bare;
    bare.LoadText("[quad]\nmode=quad\n");
    Expect(UseProfile(folder, race, bare).empty() && bare.GetOr("update", "skip", "?").empty() && Read(bare).openxr,
           "profiles: keys the ini lacks go to their defaults");

    const std::string text = ini.Text();
    Expect(!UseProfile(folder, "Missing", ini).empty() && ini.Text() == text, "profiles: a missing one changes nothing");
    Write(folder / L"Empty.ini", "\n");
    Expect(!UseProfile(folder, "Empty", ini).empty() && ini.Text() == text, "profiles: an empty one changes nothing");

    Expect(!RenameProfile(folder, race, "default").empty() && ListProfiles(folder).size() == 3, "profiles: rename replaces none");
    Expect(RenameProfile(folder, "Default", "default").empty() && RenameProfile(folder, race, "Race").empty() &&
               ListProfiles(folder) == std::vector<std::string>({"default", "Empty", "Race"}),
           "profiles: renamed");
    Expect(DeleteProfile(folder, "Empty").empty() && DeleteProfile(folder, "Empty").empty() && ListProfiles(folder).size() == 2,
           "profiles: deleted");
}

}  // namespace

int RunSelfTest(const fs::path& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / L"x64" / L"qvfr" / L"logs", ec);
    const fs::path mod = dir / L"x64" / L"qvfr";
    printf("qvfr_config self-test in %ls\n", dir.c_str());

    IniFile ini;
    ini.LoadText(DefaultIniText());
    const int comments = CountComments(ini.Text());
    Settings s = Read(ini);
    Expect(s.quad && s.openxr && s.preset == 1 && !s.Custom(), "default ini: quad, openxr, balanced, no overrides");
    Expect(Near(s.peripheral, 0.5f) && Near(s.focusX, 0.35f) && Near(s.fixedY, 0.45f) && Near(s.focusMultiplier, 1.0f),
          "default ini: balanced values");
    Expect(s.gazeKey == 0x70 && s.benchKey == 0 && s.shotKey == 0 && s.warningBox, "default ini: player hotkeys");
    Expect(!s.dlss && !s.dlssUpscale && s.dlssPreset == "k" && s.dlssOuterPreset == "f" && s.dlssFocusPreset == "k" &&
               ini.GetOr("dlaa", "key", "") == "0" && ini.GetOr("dlaa", "auto_exposure", "") == "" &&
               ini.GetOr("dlaa", "exposure", "") == "",
           "default ini: DLSS off, preset K, the periphery F, no fixed exposure, no DLSS hotkeys");
    Expect(s.mvr, "default ini: Multi-View Rendering on");
    Expect(s.fourViews && !s.mirrorsHalf && s.displaysAfterDlss && s.sunEffects && s.steadyReflections &&
               s.liveTrackFix && s.taaFix && s.mipBias,
           "tweaks: the default ini has the mirrors' half rate off, the rest on");
    {
        IniFile old;  // an ini of an older version, without the keys
        old.LoadText("[quad]\nmode=quad\n");
        const Settings o = Read(old);
        Expect(o.fourViews && !o.mirrorsHalf && o.displaysAfterDlss && o.sunEffects && o.steadyReflections &&
                   o.liveTrackFix && o.taaFix && o.mipBias,
               "tweaks: the same without the keys");
        IniFile d = ini;
        WriteReflections(d, false);
        WriteTaaFix(d, false);
        for (const auto& [sec, key, v] : {std::tuple{"debug", "mvr_four_views", "0"}, std::tuple{"quad", "mirrors_every", "2"},
                                          std::tuple{"dlaa", "displays_after_dlss", "0"},
                                          std::tuple{"debug", "sun_effects", "0"}, std::tuple{"debug", "live_track_fix", "0"},
                                          std::tuple{"dlaa", "mip_bias", "0"}})
            d.Set(sec, key, v);
        const Settings t = Read(d);
        Expect(!t.fourViews && t.mirrorsHalf && !t.displaysAfterDlss && !t.sunEffects && !t.steadyReflections &&
                   !t.liveTrackFix && !t.taaFix && !t.mipBias && ChangedRestartKeys(ini, d).empty(),
               "tweaks: every one switched, no game restart");
        WriteReflections(d, true);
        WriteTaaFix(d, true);
        Expect(Read(d).steadyReflections && Read(d).taaFix && d.GetOr("debug", "bonnet_one_image", "") == "1" &&
                   d.GetOr("debug", "taa_motion_fix", "") == "1",
               "tweaks: both keys of a switch back on");
        d.Set("debug", "mvr_four_views", "4");
        d.Set("quad", "mirrors_every", "9");
        Expect(!Read(d).fourViews && !Read(d).mirrorsHalf, "tweaks: observing only and a value out of range are off");
    }
    {
        IniFile d = ini;
        Expect(Near(s.panelWidthM, kPanelWidthM) && d.GetOr("panel", "width_m", "") == Num(kPanelWidthM),
               "default ini: the settings panel at 100%");
        bool steps = true;
        for (int n = 50; n <= 150; n += 5) {
            d.Set("panel", "width_m", Num(kPanelWidthM * n / 100));
            steps = steps && std::lround(Read(d).panelWidthM / kPanelWidthM * 100) == n;
        }
        Expect(steps && ChangedRestartKeys(ini, d).empty(), "settings panel: every size reads back as written, live");
        d.Set("panel", "width_m", "9");
        IniFile old;
        old.LoadText("[quad]\nmode=quad\n");
        Expect(Near(Read(d).panelWidthM, 2.0f) && Near(Read(old).panelWidthM, kPanelWidthM),
               "settings panel: clamped, 100% without the key");
    }
    {
        IniFile d = ini;
        Expect(Near(s.menuScale, 1.0f) && d.GetOr("quad", "menu_scale", "") == "1.00",
               "default ini: VR game menu scale at 100%");
        bool steps = true;
        for (int n = 40; n <= 100; n += 5) {
            d.Set("quad", "menu_scale", Num(n / 100.0f));
            steps = steps && std::lround(Read(d).menuScale * 100) == n;
        }
        Expect(steps && ChangedRestartKeys(ini, d).empty(), "game menu scale: every 5% step reads back, live");
        d.Set("quad", "menu_scale", "0.10");
        Expect(Near(Read(d).menuScale, 0.40f), "game menu scale: low value clamped to 40%");
        d.Set("quad", "menu_scale", "2.00");
        IniFile old;
        old.LoadText("[quad]\nmode=quad\n");
        Expect(Near(Read(d).menuScale, 1.0f) && Near(Read(old).menuScale, 1.0f),
               "game menu scale: high value clamped to 100%, 100% without the key");
    }
    {
        IniFile d = ini;
        d.Set("mvr", "mode", "off");
        const auto ch = ChangedRestartKeys(ini, d);
        Expect(!Read(d).mvr && ch.size() == 1 && ch[0] == "Multi-View Rendering (MVR) on/off",
               "MVR off needs a restart");
    }
    {
        IniFile d = ini;
        d.Set("dlaa", "mode", "dlaa");
        const auto ch = ChangedRestartKeys(ini, d);
        Expect(Read(d).dlss && !Read(d).dlssUpscale && ch.size() == 1 && ch[0] == "DLSS or FSR", "DLAA on needs a restart");
    }
    {
        // The upscaler and FSR's sharpening: live, dlss for an unknown name and without the key.
        IniFile d = ini;
        WriteDlss(d, true);
        IniFile e = d;
        Expect(Read(d).upscaler == "dlss" && Near(Read(d).fsrSharpness, 0), "the default upscaler is DLSS");
        e.Set("dlaa", "upscaler", "fsr");
        e.Set("dlaa", "fsr_sharpness", "0.35");
        Expect(Read(e).upscaler == "fsr" && Near(Read(e).fsrSharpness, 0.35f) && ChangedRestartKeys(d, e).empty(),
               "FSR and its sharpening need no restart");
        e.Set("dlaa", "upscaler", "xess");
        e.Set("dlaa", "fsr_sharpness", "7");
        Expect(Read(e).upscaler == "dlss" && Near(Read(e).fsrSharpness, 1), "an unknown upscaler is DLSS, sharpening up to 1");
    }
    {
        // The sharpening: live, off by default; its filter stays while it is off, an unknown one is LumaSharpen.
        IniFile d = ini;
        IniFile e = d;
        Expect(!Read(d).focusSharpening && Read(d).focusSharpeningFilter == "lumasharpen" &&
                   Near(Read(d).focusSharpeningStrength, 0.25f),
               "no sharpening by default, LumaSharpen at 25% when turned on");
        e.Set("quad", "focus_sharpening", "1");
        e.Set("quad", "focus_sharpening_filter", "fxaa2cas");
        e.Set("quad", "focus_sharpening_strength", "0.8");
        Expect(Read(e).focusSharpening && Read(e).focusSharpeningFilter == "fxaa2cas" &&
                   Near(Read(e).focusSharpeningStrength, 0.8f) && ChangedRestartKeys(d, e).empty(),
               "the sharpening needs no restart");
        e.Set("quad", "focus_sharpening", "0");
        Expect(!Read(e).focusSharpening && Read(e).focusSharpeningFilter == "fxaa2cas", "off keeps the sharpening's filter");
        e.Set("quad", "focus_sharpening_filter", "sharp");
        Expect(Read(e).focusSharpeningFilter == "lumasharpen", "an unknown sharpening filter is LumaSharpen");
    }
    {
        // FSR's version: the newest by default, 3 for FSR 3.1, anything else the newest, as the proxy reads it; restart.
        IniFile d = ini;
        IniFile e = d;
        Expect(Read(d).fsrVersion == 0, "FSR's version is the newest by default");
        e.Set("dlaa", "fsr_version", "3");
        const auto ch = ChangedRestartKeys(d, e);
        Expect(Read(e).fsrVersion == 3 && ch.size() == 1 && ch[0] == "FSR version", "fsr_version=3 is FSR 3.1, after a restart");
        e.Set("dlaa", "fsr_version", "4");
        Expect(Read(e).fsrVersion == 0, "fsr_version=4 is the newest");
    }
    {
        // Frame generation: off without its section and for the developers' mode, its percentage in range, live but for the
        // first time on.
        IniFile d = ini;
        Expect(Read(d).framegen == "off" && Read(d).framegenBelow == 95 && Read(d).framegenFlow, "frame generation is off");
        d.Set("framegen", "mode", "auto");
        d.Set("framegen", "auto_below_percent", "10");
        d.Set("framegen", "optical_flow", "0");
        Expect(Read(d).framegen == "auto" && Read(d).framegenBelow == 50 && !Read(d).framegenFlow &&
                   ChangedRestartKeys(ini, d) == std::vector<std::string>{"frame generation"},
               "turned on: it needs a restart");
        IniFile on = d;
        on.Set("framegen", "mode", "2x");
        on.Set("framegen", "auto_below_percent", "80");
        Expect(ChangedRestartKeys(d, on).empty() && ChangedRestartKeys(d, ini).empty(),
               "started with it on: its settings and off need none");
        d.Set("framegen", "mode", "repeat");
        Expect(Read(d).framegen == "off", "the developers' mode shows as off");
    }
    {
        // The DLSS options of the DLSS page, in quad views.
        IniFile d = ini;
        WriteDlss(d, true);
        Settings n = Read(d);
        Expect(d.GetOr("dlaa", "mode", "") == "dlaa" && DlssModeIndex(n.dlssOuterScale) == 0 && DlssModeIndex(n.dlssFocusScale) == 0,
               "DLSS on: DLAA in both views");
        WriteDlssScale(d, DlssView::Peripheral, kDlssModes[1].scale);
        n = Read(d);
        Expect(d.GetOr("dlaa", "mode", "") == "dlss" && DlssModeIndex(n.dlssOuterScale) == 1 && DlssModeIndex(n.dlssFocusScale) == 0,
               "peripheral Quality: mode=dlss, the focus stays DLAA");
        auto ch = ChangedRestartKeys(ini, d);
        Expect(ch.size() == 2 && ch[0] == "DLSS or FSR" && ch[1] == "DLSS or FSR mode of the periphery",
               "started with DLSS off: a DLSS mode needs a restart");
        IniFile dlaa = ini;
        WriteDlss(dlaa, true);
        Expect(LiveDlssModes(Read(dlaa)) && ChangedRestartKeys(dlaa, d).empty(),
               "quad views started with DLAA: an upscaling mode needs no restart");
        Expect(ChangedRestartKeys(d, dlaa).empty(), "quad views: back to DLAA needs no restart");
        IniFile off = dlaa;
        WriteDlss(off, false);
        Expect(ChangedRestartKeys(dlaa, off) == std::vector<std::string>{"DLSS or FSR"},
               "quad views started with DLAA: DLSS off needs a restart");
        IniFile st = dlaa;
        WriteQuad(st, false);
        IniFile stUp = st;
        WriteDlssScale(stUp, DlssView::Stereo, kDlssModes[1].scale);
        ch = ChangedRestartKeys(st, stUp);
        Expect(!LiveDlssModes(Read(st)) && ch.size() == 2 && ch[0] == "DLSS or FSR" && ch[1] == "DLSS or FSR mode",
               "quad views off, started with DLAA: the first upscaling mode needs a restart");
        Expect(LiveDlssModes(Read(stUp)) && ChangedRestartKeys(stUp, st).empty(),
               "quad views off, started with upscaling: DLAA needs no restart");
        WriteDlss(d, false);
        Expect(!Read(d).dlss && !Read(d).dlssUpscale, "DLSS off");
        WriteDlss(d, true);
        n = Read(d);
        Expect(n.dlssUpscale && DlssModeIndex(n.dlssOuterScale) == 1, "DLSS on again: the chosen modes are back");
        WriteDlssScale(d, DlssView::Peripheral, kDlssModes[0].scale);
        Expect(d.GetOr("dlaa", "mode", "") == "dlaa", "both views DLAA: mode=dlaa");
        WriteDlssPreset(d, DlssView::Focus, "m");
        n = Read(d);
        Expect(n.dlssFocusPreset == "m" && n.dlssOuterPreset == "f" && n.dlssPreset == "k", "a preset for the focus only");
        IniFile e = d;
        WriteDlssPreset(e, DlssView::Peripheral, "j");
        Expect(Read(e).dlssOuterPreset == "j" && ChangedRestartKeys(d, e).empty(), "a preset needs no restart");
        WriteDlssPreset(e, DlssView::Focus, "f");
        Expect(Read(e).dlssFocusPreset == "f" && e.GetOr("dlaa", "focus_preset", "") == "f", "preset F for the focus");
        // A game started with upscaling: its modes change live, also to DLAA in both views.
        WriteDlssScale(d, DlssView::Focus, kDlssModes[1].scale);
        e = d;
        WriteDlssScale(e, DlssView::Peripheral, kDlssModes[3].scale);
        Expect(ChangedRestartKeys(d, e).empty(), "started with upscaling: another mode needs no restart");
        WriteDlssScale(e, DlssView::Peripheral, kDlssModes[0].scale);
        WriteDlssScale(e, DlssView::Focus, kDlssModes[0].scale);
        Expect(e.GetOr("dlaa", "mode", "") == "dlaa" && ChangedRestartKeys(d, e).empty(),
               "started with upscaling: DLAA in both views needs no restart");
        WriteDlss(e, false);
        Expect(ChangedRestartKeys(d, e) == std::vector<std::string>{"DLSS or FSR"}, "started with upscaling: DLSS off needs a restart");
    }
    {
        // An ini made by hand: scales without their own keys, stale scales with mode=dlaa, a scale of no mode.
        IniFile d;
        d.LoadText("[quad]\nmode=quad\n[dlaa]\nmode=dlss\n");
        Settings n = Read(d);
        Expect(n.dlssUpscale && Near(n.dlssOuterScale, 0.67f) && Near(n.dlssFocusScale, 0.67f), "mode=dlss without scales: the proxy's 0.67");
        d.LoadText("[quad]\nmode=quad\n[dlaa]\nmode=dlss\nrender_scale=0.5\nfocus_render_scale=0.75\npreset=default\n");
        n = Read(d);
        Expect(DlssModeIndex(n.dlssOuterScale) == 3 && DlssModeIndex(n.dlssFocusScale) == -1 && n.dlssFocusPreset == "k",
               "render_scale as the fallback, a custom scale, preset default as K");
        d.LoadText("[quad]\nmode=quad\n[dlaa]\nmode=dlaa\nouter_render_scale=0.67\nfocus_render_scale=0.67\n");
        n = Read(d);
        Expect(n.dlss && !n.dlssUpscale && Near(n.dlssOuterScale, 1) && Near(n.dlssFocusScale, 1), "mode=dlaa shows DLAA whatever the scales");
        WriteDlssScale(d, DlssView::Focus, 0.5f);
        n = Read(d);
        Expect(n.dlssUpscale && Near(n.dlssFocusScale, 0.5f) && Near(n.dlssOuterScale, 1), "from mode=dlaa: the other view stays as shown");
        WriteDlss(d, false);
        d.Set("nr", "mode", "final");
        d.Set("dlaa", "mode", "dlaa");
        WriteDlss(d, false);
        WriteDlss(d, true);
        Expect(d.GetOr("dlaa", "mode", "") == "dlaa", "DLSS off from mode=dlaa: on again gives DLAA, not the old scales");
        d.LoadText("[quad]\nmode=off\n[dlaa]\nmode=dlss\nrender_scale=0.58\nouter_render_scale=1.0\nfocus_render_scale=1.0\n");
        n = Read(d);
        Expect(DlssModeIndex(n.dlssScale) == 2, "stereo: render_scale");
        WriteQuad(d, true);
        Expect(d.GetOr("dlaa", "mode", "") == "dlaa", "quad views on with nothing to upscale: mode=dlaa");
        WriteQuad(d, false);
        Expect(d.GetOr("dlaa", "mode", "") == "dlss" && DlssModeIndex(Read(d).dlssScale) == 2,
               "quad views off again: the stereo mode comes back");
        d.LoadText("[quad]\nmode=quad\n[dlaa]\nmode=dlss\nrender_scale=1.0\nouter_render_scale=0.33\n"
                   "focus_render_scale=1.0\n");
        WriteQuad(d, false);
        Expect(d.GetOr("dlaa", "mode", "") == "dlaa", "quad views off, DLAA in stereo: mode=dlaa");
        WriteDlss(d, false);
        WriteDlss(d, true);
        WriteQuad(d, true);
        n = Read(d);
        Expect(n.dlssUpscale && Near(n.dlssOuterScale, 0.33f) && Near(n.dlssFocusScale, 1),
               "quad views on again: their modes come back");
        d.LoadText("[quad]\nmode=quad\n[dlaa]\nmode=dlaa\nrender_scale=1.0\nouter_render_scale=0.5\n");
        WriteQuad(d, false);
        WriteQuad(d, true);
        Expect(d.GetOr("dlaa", "mode", "") == "dlaa", "DLAA in quad views stays, not the old scales");
        d.LoadText("[quad]\nmode=quad\n[dlaa]\nmode=off\nouter_render_scale=0.5\n");
        WriteQuad(d, false);
        Expect(d.GetOr("dlaa", "mode", "") == "off" && d.GetOr("quad", "mode", "") == "off", "DLSS off stays off");
    }
    Expect(!s.nr && Near(s.nrIntensity, 1) && Near(s.nrStrength, 1) && s.nrStyle == 0 && s.nrPreset == 0 &&
               s.nrAutoMask && s.nrOuter && s.nrOuterStep == 2 && Near(s.nrOuterArea, 1) && !s.nrOuterSeparate,
           "default ini: DLSS5 off, the proxy's defaults (outer on at 1/2)");
    {
        IniFile d = ini;
        d.Set("dlaa", "key", "0x70");
        d.Set("debug", "cull_key", "0x73");
        WriteHotkey(d, "debug", "gaze_key", 0);
        Expect(Read(d).gazeKey == 0 && d.GetOr("dlaa", "key", "") == "0x70", "hotkey off: the tester keys stay");
        WriteHotkey(d, "debug", "gaze_key", kGazeHotkey);
        Expect(Read(d).gazeKey == 0x70 && d.GetOr("dlaa", "key", "") == "0" &&
                   d.GetOr("debug", "cull_key", "") == "0x73",
               "hotkey on: only the tester key on the same key is off");
        WriteHotkey(d, "benchmark", "key", kBenchHotkey);
        WriteHotkey(d, "quad", "shot_key", kShotHotkey);
        const Settings n = Read(d);
        Expect(n.shotKey == 0x73 && n.benchKey == 0x74 && d.GetOr("debug", "cull_key", "") == "0",
               "screenshot F4, benchmark F5");
    }
    {
        IniFile d = ini;
        Expect(s.panelMod == 0xA3 && s.panelKey == 0x71 && s.fpsHud.modifier == 0xA3 && s.fpsHud.key == 0x72,
               "default ini: right Ctrl + F2 and F3");
        auto problem = [&](Shortcut w, int mod, int key) { return !ShortcutProblem(Read(d), w, mod, key).empty(); };
        Expect(!problem(Shortcut::Panel, 0xA2, 0x71) && !problem(Shortcut::Panel, 0xA3, 0x71) &&
                   !problem(Shortcut::Panel, 0, 0x77) && !problem(Shortcut::Overlay, 0xA2, 0x24),
               "shortcuts: left Ctrl, the same one again, F8 alone, left Ctrl + Home");
        Expect(problem(Shortcut::Panel, 0xA3, 0x72) && problem(Shortcut::Panel, 0, 0x72) &&
                   problem(Shortcut::Panel, 0x11, 0x72) && !problem(Shortcut::Panel, 0xA2, 0x72),
               "shortcuts: the overlay's one is taken, also without its modifier");
        Expect(problem(Shortcut::Overlay, 0xA3, 0x71) && problem(Shortcut::Overlay, 0xA3, 0x70) &&
                   problem(Shortcut::Overlay, 0xA3, 0x73) && problem(Shortcut::Overlay, 0xA3, 0x74),
               "shortcuts: the panel, eye tracking, screenshot and benchmark hotkeys are taken");
        Expect(problem(Shortcut::Panel, 0, 'A') && problem(Shortcut::Panel, 0xA2, 0x26) &&
                   problem(Shortcut::Panel, 0xA2, 0xA3) && problem(Shortcut::Panel, 0xA4, 0x73),
               "shortcuts: no letter alone, arrow key, modifier alone or Alt + F4");
        d.Set("debug", "cull_key", "0x71");
        d.Set("fps_hud", "hotkey", "0");
        WriteShortcut(d, Shortcut::Panel, 0xA2, 0x71);
        WriteShortcut(d, Shortcut::Overlay, 0xA2, 0x72);
        const Settings n = Read(d);
        Expect(n.panelMod == 0xA2 && n.panelKey == 0x71 && n.fpsHud.modifier == 0xA2 && n.fpsHud.key == 0x72 &&
                   n.fpsHud.hotkey && d.GetOr("debug", "cull_key", "") == "0" && ChangedRestartKeys(ini, d).empty(),
               "shortcuts: left Ctrl + F2 and F3 written, live");
        WriteOverlayPlace(d, -12, 7);
        Settings o = Read(d);
        Expect(o.fpsHud.position == hud::Custom && hud::AnglesOf(o.fpsHud).right == -12 && hud::AnglesOf(o.fpsHud).up == 7 &&
                   ChangedRestartKeys(ini, d).empty(),
               "overlay: a custom place, live");
        WriteOverlayPlace(d, 22, -6);
        o = Read(d);
        Expect(o.fpsHud.position == hud::Right && hud::AnglesOf(o.fpsHud).right == 22 && d.GetOr("fps_hud", "horizontal_deg", "") == "-12",
               "overlay: the angles of a named place are that place");
        IniFile old;
        old.LoadText("[quad]\nmode=quad\n");
        WriteShortcut(old, Shortcut::Panel, 0, 0x77);
        Expect(Read(old).panelMod == 0 && Read(old).panelKey == 0x77, "shortcuts: an ini without [panel] gets it");
    }
    {
        IniFile d = ini;
        WriteNr(d, true);
        Settings n = Read(d);
        const auto ch = ChangedRestartKeys(ini, d);
        Expect(n.nr && n.dlss && d.GetOr("nr", "mode", "") == "final" && ch.size() == 1 && ch[0] == "DLSS or FSR",
               "DLSS5 on: [nr] mode=final and DLSS on (only DLSS needs a restart)");
        WriteNr(d, false);
        n = Read(d);
        Expect(!n.nr && n.dlss, "DLSS5 off: DLSS stays on");
        WriteDlssScale(d, DlssView::Focus, kDlssModes[2].scale);
        WriteNr(d, true);
        Expect(d.GetOr("dlaa", "mode", "") == "dlss" && DlssModeIndex(Read(d).dlssFocusScale) == 2,
               "DLSS5 on keeps the chosen DLSS mode");
        WriteDlss(d, false);
        n = Read(d);
        Expect(!n.dlss && !n.nr, "DLSS off turns DLSS5 off too");
        d.Set("nr", "outer_resolution", "0.333");
        d.Set("nr", "outer_atlas", "separate");
        d.Set("nr", "intensity", "1.5");
        n = Read(d);
        Expect(n.nrOuterStep == 3 && n.nrOuterSeparate && Near(n.nrIntensity, 1.5f), "DLSS5 options read back");
    }

    Expect(ini.Set("quad", "peripheral_multiplier", Num(0.4f)), "set an empty key");
    s = Read(ini);
    Expect(s.givenPeripheral && Near(s.peripheral, 0.4f) && s.Custom(), "override wins over the preset");
    Expect(!ini.Set("quad", "peripheral_multiplier", "0.4"), "same value: no change");

    WritePreset(ini, 2);
    s = Read(ini);
    Expect(s.preset == 2 && !s.Custom() && Near(s.peripheral, 0.4f) && Near(s.focusX, 0.3f) && Near(s.fixedX, 0.4f),
          "preset performance clears the overrides");
    Expect(ini.GetOr("quad", "preset", "") == "performance", "preset written");
    Expect(CountComments(ini.Text()) == comments, "comments kept");

    IniFile before = ini;
    ini.Set("quad", "horizontal_focus_offset", Num(0.1f));
    Expect(ChangedRestartKeys(before, ini).empty(), "an offset needs no restart");
    ini.Set("quad", "focus_multiplier", Num(1.3f));
    const auto changed = ChangedRestartKeys(before, ini);
    Expect(changed.size() == 1 && changed[0] == "focus resolution", "focus resolution needs a restart");

    IniFile sparse, full;
    sparse.LoadText("[quad]\nmode=quad\n[dlaa]\nouter_render_scale=1.0\nfocus_render_scale=1.0\n");
    full.LoadText(DefaultIniText());
    Expect(ChangedRestartKeys(sparse, full).empty() && ChangedRestartKeys(full, sparse).empty(),
           "a missing key is the default: no restart");

    ini.Set("quad", "new_key", "1");
    ini.Set("newsection", "a", "b");
    std::string v;
    Expect(ini.Get("quad", "new_key", v) && v == "1" && ini.Get("newsection", "a", v) && v == "b", "keys and sections added");
    Expect(Num(0.35f) == "0.35" && Num(1.0f) == "1.0" && Num(-0.1f) == "-0.1" && Num(0.0f) == "0.0", "number format");

    const fs::path iniPath = mod / L"qvfr.ini";
    Expect(ini.Save(iniPath), "atomic save");
    IniFile back;
    Expect(back.Load(iniPath) && back.Text() == ini.Text(), "load what was saved");
    Expect(GetPrivateProfileIntW(L"quad", L"new_key", 0, iniPath.c_str()) == 1, "Windows profile API reads the saved file");

    Write(mod / L"logs" / L"qvfr_20261102_100000_AMS2AVX.log", "[ 1.0] old\n");
    Write(mod / L"logs" / L"qvfr_sboys_driver.log", "[ 1.0] Note: No valid gaze in a saved copy.\n");
    Write(mod / L"logs" / L"qvfr_20261102_201721_AMS2AVX.log",
          "[       6.3] Settings C:\\x\\qvfr.ini: [runtime] path=openxr opencomposite=\"\" openxr_layer=1\n"
          "[     181.2] IVRSystem_026::GetRecommendedRenderTargetSize = 8192 x 6864\n"
          "[     595.4] IVRSystem::GetRecommendedRenderTargetSize = 3277 x 2746 (quad focus size; SteamVR 8192 x 6864)  [call 1]\n"
          "[     600.0] WARNING: The game runs as X.\n"
          "[   27527.9] Detected (20 s after the first frame):\n"
          "[   27527.9]   Game: AMS2AVX.exe, supported build\n"
          "[   27527.9]   Gaze: SteamVR, valid in 100.0% of 968 frames\n"
          "[   27527.9]   DLAA: on (waiting for the first TAA frame)\n"
          "[   27528.0]   Findings: 1 warning(s), 0 note(s)\n"
          "[   27600.0] Note: something.\n"
          "[   27700.0] Detected update: DLAA: on in quad views (DLSS Super Resolution: focus 67%, peripheral 50%)\n");
    const LogInfo log = ReadNewestLog(mod / L"logs");
    Expect(log.found && log.file.filename() == L"qvfr_20261102_201721_AMS2AVX.log" && log.when == "2026-11-02 20:17:21", "newest log");
    Expect(log.gridW == 8192 && log.gridH == 6864 && log.openxr, "SteamVR resolution and path from the log");
    Expect(log.detectedWritten && log.detected.size() == 4 && log.detected[1].rfind("Gaze: ", 0) == 0, "Detected block");
    Expect(log.detected[2] == "DLAA: on in quad views (DLSS Super Resolution: focus 67%, peripheral 50%)",
           "Detected update replaces its line");
    Expect(log.findings.size() == 2 && log.findings[0] == "WARNING: The game runs as X." && log.findings[1] == "Note: something.",
          "findings");

    // Files: a fake game folder. The spare proxy and the one in x64 differ, then Repair makes them the same.
    Write(dir / L"AMS2AVX.exe", "exe");
    fs::create_directories(mod / L"proxy", ec);
    Write(mod / L"proxy" / L"openvr_api.dll", "MZ...ams2-qvfr openvr_api.dll proxy, build B");
    Write(dir / L"x64" / L"openvr_api.dll", "MZ...ams2-qvfr openvr_api.dll proxy, build A");
    FileState f = CheckFiles(mod, false);
    Expect(f.gameFolder && f.spare && f.gameDll == GameDll::ProxyOther, "files: an older proxy in x64");
    auto dlssRow = [](const FileState& st) {
        for (const Check& c : st.checks)
            if (c.item == "x64\\qvfr\\nvngx_dlss.dll") return c.status;
        return Status::Ok;
    };
    Expect(!f.dlss && dlssRow(f) == Status::Info && dlssRow(CheckFiles(mod, false, true)) == Status::Error,
           "files: nvngx_dlss.dll missing is a note without DLAA, an error with it");
    Write(mod / L"nvngx_dlss.dll", "MZ dlss");
    f = CheckFiles(mod, false, true);
    Expect(f.dlss && dlssRow(f) == Status::Ok, "files: nvngx_dlss.dll present");
    auto rowOf = [](const FileState& st, const char* item) {
        for (const Check& c : st.checks)
            if (c.item == item) return (int)c.status;
        return -1;
    };
    const char* const kFsrRow = "x64\\qvfr\\amd_fidelityfx_*_dx12.dll";
    Write(mod / L"amd_fidelityfx_loader_dx12.dll", "MZ amd");
    Expect(rowOf(CheckFiles(mod, false, true), kFsrRow) == (int)Status::Info, "files: one of AMD FSR's two DLLs is a note");
    Write(mod / L"amd_fidelityfx_upscaler_dx12.dll", "MZ amd");
    Expect(CheckFiles(mod, false, true).fsr && rowOf(CheckFiles(mod, false, true), kFsrRow) == (int)Status::Ok,
           "files: AMD FSR's DLLs present");
    Expect(rowOf(f, "x64\\qvfr\\nvngx_dlssnr.dll") == -1 &&
               rowOf(CheckFiles(mod, false, true, true), "x64\\qvfr\\nvngx_dlssnr.dll") == (int)Status::Error,
           "files: the DLSS5 model is no row without DLSS5, an error with it");
    Write(mod / L"nvngx_dlssnr.dll", "MZ nr");
    Write(mod / L"nvngx.dll_qvfr_nr.dll", "MZ fwd");
    f = CheckFiles(mod, false, true, true);
    Expect(f.nrModel && f.nrForwarder && rowOf(f, "x64\\qvfr\\nvngx_dlssnr.dll") == (int)Status::Ok &&
               rowOf(f, "x64\\qvfr\\nvngx.dll_qvfr_nr.dll") == (int)Status::Ok,
           "files: the DLSS5 files present");
    Write(dir / L"x64" / L"openvr_api.dll", "MZ... OpenComposite ...");
    Expect(CheckFiles(mod, false).gameDll == GameDll::OpenComposite, "files: OpenComposite in x64");
    if (GameRunning()) {
        printf("  skip  Repair (the game is running)\n");
    } else {
        const std::string msg = RepairProxy(mod);
        f = CheckFiles(mod, false);
        Expect(f.gameDll == GameDll::Proxy, ("Repair: " + msg).c_str());
        size_t kept = 0;
        for (const auto& e : fs::directory_iterator(mod / L"backup", ec)) kept += e.path().extension() == L".dll";
        Expect(kept == 1, "Repair kept the OpenComposite DLL in backup");
    }
    TestUpdates(dir, mod);
    TestGameSettings(dir);
    TestProfiles(dir);
    printf("%s (%d failures)\n", g_fail ? "qvfr_config self-test FAILED" : "qvfr_config self-test OK", g_fail);
    return g_fail ? 1 : 0;
}
