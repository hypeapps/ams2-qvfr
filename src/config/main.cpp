// qvfr_config: the settings GUI of ams2-qvfr (M8.6, docs/handoff-m86-gui.md). Lives in the game's x64\qvfr\ next to
// qvfr.ini and the logs. Pages: Settings (written to qvfr.ini at once; the proxy picks up the live keys within about a
// second), Resolution (outer and focus over the field of view, from the SteamVR resolution in the newest log), Status
// (the newest log's Detected block and findings), Files (check and repair) and Log (the end of the newest log).
//
// The window is RmlUi (HTML/CSS-like): ui/main.rml + ui/style.rcss and the fonts are resources of the exe; this file
// binds them to the settings code through one data model ("s").
//
//   qvfr_config.exe                   the mod folder is the exe's folder
//   qvfr_config.exe --home <folder>   another mod folder (tests)
//   qvfr_config.exe --tab <0..6>      open on that page (screenshots)
//   qvfr_config.exe --ui <folder>     load the .rml and .rcss files from that folder (styling without a rebuild)
//   qvfr_config.exe --game-settings <file>  another graphicsconfigopenvrdx11.xml than the game's in Documents (tests)
//   qvfr_config.exe --selftest <dir>  tests of the ini, settings, log, file and update code in <dir> without a window
//   qvfr_config.exe --updated <old>   started by an update from version <old> (the window says so)
//   qvfr_config.exe --went-back <v>   started by going back from version <v>
// QVFR_GUI_TRACE=<file> logs mouse events and their targets (for tests that click through window messages).

#include <windows.h>

#include <dwmapi.h>
#include <shellapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <RmlUi/Core.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "RmlUi_Backend.h"
#include "files.h"
#include "game_settings.h"
#include "ini_file.h"
#include "log_reader.h"
#include "presets.h"
#include "profiles.h"
#include "settings.h"
#include "shortcut_keys.h"
#include "update.h"

namespace fs = std::filesystem;
using namespace qvfr::config;
namespace presets = qvfr::presets;
namespace hud = qvfr::hud;
namespace keys = qvfr::keys;

int RunSelfTest(const fs::path& dir);  // selftest.cpp

namespace {

const char* kTitle = "AMS2 QVFR";  // also the window class name (the backend uses the title)

double Now() {
    static const auto t0 = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

std::string ReadFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return {};
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string Fmt(const char* f, ...) {
    char b[256];
    va_list a;
    va_start(a, f);
    vsnprintf(b, sizeof(b), f, a);
    va_end(a);
    return b;
}

// A PNG as the 32-bit TGA that RmlUi's renderer loads, "" when it cannot be read.
std::string PngToTga(std::string png) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> bgra;
    UINT w = 0, h = 0;
    if (png.empty() || FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
        FAILED(wic->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory((BYTE*)png.data(), (DWORD)png.size())) ||
        FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) ||
        FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.Get(), &bgra)) ||
        FAILED(bgra->GetSize(&w, &h)) || !w || !h || w > 4096 || h > 4096)
        return {};
    std::string tga(18 + (size_t)w * h * 4, '\0');
    tga[2] = 2;  // uncompressed colours
    tga[12] = (char)(w & 0xFF);
    tga[13] = (char)(w >> 8);
    tga[14] = (char)(h & 0xFF);
    tga[15] = (char)(h >> 8);
    tga[16] = 32;         // bits a pixel
    tga[17] = 0x20 | 8;  // top row first, 8 bits of alpha
    if (FAILED(bgra->CopyPixels(nullptr, w * 4, w * h * 4, (BYTE*)tga.data() + 18))) return {};
    return tga;
}

// ---------------------------------------------------------------- files: UI from resources, everything else from disk

class Files : public Rml::FileInterface {
public:
    fs::path uiDir;  // --ui: the UI files from disk

    Rml::FileHandle Open(const Rml::String& path) override {
        auto f = std::make_unique<Open_>();
        const fs::path p = fs::u8path(path);
        const std::string ext = p.extension().string();
        if (ext == ".rml" || ext == ".rcss" || ext == ".png") {
            if (!uiDir.empty()) {
                f->data = ReadFile(uiDir / p.filename());
            } else {
                std::wstring name = p.filename().wstring();  // main.rml -> MAIN_RML (qvfr_config.rc)
                for (wchar_t& c : name) c = c == L'.' ? L'_' : (wchar_t)towupper(c);
                HRSRC r = FindResourceW(nullptr, name.c_str(), MAKEINTRESOURCEW(10));  // RT_RCDATA
                HGLOBAL h = r ? LoadResource(nullptr, r) : nullptr;
                if (h) f->data.assign((const char*)LockResource(h), SizeofResource(nullptr, r));
            }
            if (ext == ".png") f->data = PngToTga(std::move(f->data));
        } else {
            f->data = ReadFile(p);
        }
        if (f->data.empty()) return 0;
        return (Rml::FileHandle)f.release();
    }
    void Close(Rml::FileHandle file) override { delete (Open_*)file; }
    size_t Read(void* buffer, size_t size, Rml::FileHandle file) override {
        Open_* f = (Open_*)file;
        const size_t n = (std::min)(size, f->data.size() - f->pos);
        memcpy(buffer, f->data.data() + f->pos, n);
        f->pos += n;
        return n;
    }
    bool Seek(Rml::FileHandle file, long offset, int origin) override {
        Open_* f = (Open_*)file;
        const long long base = origin == SEEK_SET ? 0 : origin == SEEK_CUR ? (long long)f->pos : (long long)f->data.size();
        const long long to = base + offset;
        if (to < 0 || to > (long long)f->data.size()) return false;
        f->pos = (size_t)to;
        return true;
    }
    size_t Tell(Rml::FileHandle file) override { return ((Open_*)file)->pos; }

private:
    struct Open_ {
        std::string data;
        size_t pos = 0;
    };
};

// ---------------------------------------------------------------- application state

// Rows of the lists on the Status and Files pages, as the page binds them.
struct Finding {
    bool warn = false;
    Rml::String text;
};
struct KeyValue {
    Rml::String key, value;
};
struct FileRow {
    Rml::String cls, mark, item, detail;  // cls: ok / info / warn / err
};
struct LogLine {
    Rml::String cls, text;  // cls: warn (WARNING lines), note (Note: lines) or empty
};

// The DLSS options of the DLSS page: one row per kind of view, one tile per mode.
struct DlssViewRow {
    int id = 0;  // DlssView
    Rml::String name, desc, size, preset, custom;
    int mode = -1;  // index in kDlssModes, -1 = another scale
    bool restart = false;
};
struct DlssModeRow {
    Rml::String name, bar;  // bar: the share of the pixels rendered, as a width
    int pct = 0;
};

// A profile in the list on the Settings page (profiles.h).
struct ProfileRow {
    std::string name, summary;
    bool operator==(const ProfileRow&) const = default;
};
// What the profile card shows under the list: its actions, a name to type, or the question before Delete.
enum class ProfileMode { Actions, New, Rename, Delete };

constexpr size_t kLogLines = 400;  // the Log page shows the end of the log
// Pages by `page` in main.rml: 0 Settings, 1 Resolution, 2 Status, 3 Files, 4 Log, 5 Overlays, 6 DLSS.
constexpr int kPages = 7;

// An update check, install or going back on a worker thread (update.h). The worker sets `done` last; Poll takes the
// outcome on the window's thread.
struct UpdateJob {
    enum class Kind { Check, Install, Restore } kind = Kind::Check;
    std::atomic<bool> done{false};
    std::atomic<unsigned long long> got{0};  // bytes downloaded (Install)
    bool found = false;                      // Check: a newer release
    bool preReleases = false;                // Check: pre-releases were included
    std::string error;
    Release release;
    InstallResult result;
};

// "Press keys": the next key combination becomes a shortcut.
struct Recording {
    bool on = false;
    Shortcut which = Shortcut::Panel;
    int page = 0;           // the page it started on; leaving it cancels
    HHOOK hook = nullptr;   // the window thread's key messages; stays until the keys pressed are released
    std::vector<int> held;  // modifiers held, the last pressed at the end
    std::string problem;    // why the last combination was refused
    Shortcut problemOf = Shortcut::Panel;
};

struct App {
    fs::path home, iniPath, logDir, profileDir;
    IniFile ini;
    unsigned long long iniTime = 0;
    bool dirty = false;
    double lastSave = 0, lastPoll = -10;
    std::string saveError;
    Settings s;
    // Profiles. The one in use has its name in the ini once there are any; until then qvfr.ini alone shows as "Default".
    std::string profile;
    bool storeProfile = false;  // its file does not have the last changes yet
    std::vector<ProfileRow> profiles;
    unsigned long long profilesTime = 0;  // the folder's, when the list was read
    bool profilesChanged = false;         // the page's list is to be filled again
    std::string listedProfile;            // the list's value as last filled; another one is the player's choice
    ProfileMode profileMode = ProfileMode::Actions;
    Rml::String profileName;              // the field
    bool focusProfileName = false;
    double holdListUntil = 0;             // until then the list keeps its place in the window
    std::string nameError, profileError, storeError;
    // The game and the restart note: the ini as it was when the game was first seen running.
    bool game = false, haveStart = false;
    IniFile atStart;
    Settings start;       // Read(atStart): the values the running game started with
    std::string restart;  // labels of the changed restart keys while the game runs
    LogInfo log;
    unsigned long long logTime = 0;
    std::vector<Finding> findings;
    std::vector<KeyValue> detected;
    std::vector<LogLine> logLines;
    size_t logTotal = 0;     // lines in the whole log
    bool scrollLog = false;  // move the Log page to its end after the next layout
    bool noGaze = false;     // the last game start logged the proxy's no-gaze note (eye tracking on, no valid gaze)
    FileState files;
    std::vector<FileRow> fileRows;
    std::string filesMsg;
    std::string confirm;           // "repair" / "valve" while asking, else empty
    // Render resolution of the preview: taken from the newest log at the start and whenever a new log has another one;
    // the person can type another (preview only, not saved).
    int manualW = 4032, manualH = 3384;
    unsigned logGridW = 0, logGridH = 0;  // the newest log's value the fields were last set from
    // "Reset to the defaults" asks first; any change hides the question.
    bool askReset = false;
    // The preview shows the eye-tracking or the fixed size; it follows the setting until the person picks one there.
    bool previewDfr = true, lastFollow = true;
    std::vector<DlssViewRow> dlssViews;
    std::vector<DlssModeRow> dlssModes;
    // The game's VR graphics settings (game_settings.h), read again when the file changes; the outcome of Switch to TAA.
    fs::path gameFile;
    GameAa gameAa;
    unsigned long long gameFileTime = 0;
    std::string gameAaMsg;
    bool gameAaOk = false;
    int page = 0;
    Recording rec;
    Rml::Vector2f grabMouse;  // dragging the overlay: where the mouse and the overlay were at the press
    float grabRight = 0, grabUp = 0, grabScale = 1, grabReach = 1;  // reach: from the overlay's centre to the mouse
    Rml::Vector2f grabCentre;
    bool grabCorner = false;
    Rml::DataModelHandle model;
    // Updates. upd: idle, checking, failed, newest, available, skipped, installing, install_failed.
    HWND hwnd = nullptr;
    std::string upd = "idle";
    Release release;  // the newest release found
    std::string updError, updMessage, backError;
    Backup backup;
    bool haveBackup = false, askBack = false;
    unsigned long long shownStep = 0;  // the download's progress shown, in tenths of a MB
    std::shared_ptr<UpdateJob> job;
    std::wstring restartArgs;  // set: the loop ends and the GUI in place starts with these arguments
};

App g;

void RefreshDlss();

void Dirty() {
    if (!g.model) return;
    RefreshDlss();
    g.model.DirtyAllVariables();
}

void FollowSetting() {
    if (g.s.followGaze != g.lastFollow) g.previewDfr = g.lastFollow = g.s.followGaze;
}

void Changed() {
    g.s = Read(g.ini);
    FollowSetting();
    g.dirty = g.storeProfile = true;
    g.askReset = false;
    Dirty();
}

void Set(const char* sec, const char* key, const std::string& v) {
    if (g.ini.Set(sec, key, v)) Changed();
}

// ---------------------------------------------------------------- the overlay's place

// The view on the page, degrees to each side of straight ahead.
constexpr float kViewRight = hud::kMaxHorizontalDeg, kViewUp = hud::kMaxVerticalDeg;

int OverlayRight() { return (int)std::lround(hud::AnglesOf(g.s.fpsHud).right); }
int OverlayUp() { return (int)std::lround(hud::AnglesOf(g.s.fpsHud).up); }

void PlaceOverlay(int right, int up) {
    right = std::clamp(right, -(int)hud::kMaxHorizontalDeg, (int)hud::kMaxHorizontalDeg);
    up = std::clamp(up, -(int)hud::kMaxVerticalDeg, (int)hud::kMaxVerticalDeg);
    if (right == OverlayRight() && up == OverlayUp()) return;
    WriteOverlayPlace(g.ini, right, up);
    Changed();
}

// The angle in the view of px of the overlay's picture.
float OverlayDegrees(float px) {
    return 2 * std::atan(0.2f * g.s.fpsHud.scale * px / 880 / 2 / hud::kDistanceM) * 180 / 3.14159265f;
}

// ---------------------------------------------------------------- "Press keys"

// Generic modifier codes of a key message -> the left or right key.
int SidedKey(int vk, LPARAM lp) {
    const bool extended = (lp & (1 << 24)) != 0;
    if (vk == VK_CONTROL) return extended ? VK_RCONTROL : VK_LCONTROL;
    if (vk == VK_MENU) return extended ? VK_RMENU : VK_LMENU;
    if (vk == VK_SHIFT) return MapVirtualKeyW((UINT)(lp >> 16) & 0xFF, MAPVK_VSC_TO_VK_EX) == VK_RSHIFT ? VK_RSHIFT : VK_LSHIFT;
    return vk;
}

void Unhook() {
    if (g.rec.hook) UnhookWindowsHookEx(g.rec.hook);
    g.rec.hook = nullptr;
    g.rec.held.clear();
}

void StopRecording() {
    if (!g.rec.on) return;
    g.rec.on = false;
    if (g.rec.held.empty()) Unhook();
    Dirty();
}

// The window's key messages while recording; none of them reaches the page.
LRESULT CALLBACK RecordKey(int code, WPARAM wp, LPARAM lp) {
    if (code < 0) return CallNextHookEx(nullptr, code, wp, lp);
    if (code != HC_ACTION) return 1;
    Recording& r = g.rec;
    const int vk = SidedKey((int)wp, lp);
    const bool up = (lp & (1LL << 31)) != 0, repeat = !up && (lp & (1LL << 30)) != 0;
    if (keys::IsModifier(vk)) {
        if (!repeat) std::erase(r.held, vk);
        if (!up && !repeat) r.held.push_back(vk);
        if (!r.on && r.held.empty()) Unhook();
        Dirty();
    } else if (r.on && !up && !repeat) {
        const int mod = r.held.empty() ? 0 : r.held.back();
        if (vk == VK_ESCAPE) {
            r.problem.clear();
            StopRecording();
        } else {
            r.problem = ShortcutProblem(g.s, r.which, mod, vk);
            r.problemOf = r.which;
            if (r.problem.empty()) {
                WriteShortcut(g.ini, r.which, mod, vk);
                Changed();
                StopRecording();
            }
            Dirty();
        }
    }
    PostMessageW(g.hwnd, WM_NULL, 0, 0);  // the message is dropped here: wakes the power-save loop to draw
    return 1;
}

void StartRecording(Shortcut which) {
    Unhook();
    g.rec.which = which;
    g.rec.page = g.page;
    g.rec.problem.clear();
    g.rec.hook = SetWindowsHookExW(WH_KEYBOARD, &RecordKey, nullptr, GetCurrentThreadId());
    g.rec.on = g.rec.hook != nullptr;
    Dirty();
}

// Leaving the page or the window cancels; key releases are not seen from another window.
void PollRecording() {
    if (g.rec.on && g.page != g.rec.page) StopRecording();
    if (g.rec.hook && GetForegroundWindow() != g.hwnd) {
        StopRecording();
        Unhook();
    }
    if (!g.rec.problem.empty() && g.page != g.rec.page) {
        g.rec.problem.clear();
        Dirty();
    }
}

void Reload() {
    const bool loaded = g.ini.Load(g.iniPath);
    g.iniTime = FileTime(g.iniPath);
    // An ini without a name (a new default one) becomes a profile of its own, so it replaces none of the others.
    g.profile = ActiveProfile(g.ini);
    if (g.profile.empty()) {
        std::error_code ec;
        g.profile = FreeProfileName(g.profileDir);
        if (loaded && fs::exists(g.profileDir, ec) && g.ini.Set("profile", "name", g.profile)) g.dirty = true;
    }
    g.storeProfile = loaded;
    g.s = Read(g.ini);
    FollowSetting();
    Dirty();
}

// ---------------------------------------------------------------- profiles (profiles.h)

bool ProfilesOn() { return !ActiveProfile(g.ini).empty(); }

// The settings into the file of the profile in use, when there are profiles.
bool StoreActive() {
    std::string error;
    if (ProfilesOn()) error = StoreProfile(g.profileDir, g.profile, g.ini);
    g.storeProfile = !error.empty();
    if (error != g.storeError) {
        g.storeError = error;
        Dirty();
    }
    return error.empty();
}

void RefreshProfiles() {
    g.profilesTime = FileTime(g.profileDir);
    std::vector<std::string> names = ListProfiles(g.profileDir);
    if (std::none_of(names.begin(), names.end(), [](const std::string& n) { return SameProfile(n, g.profile); }))
        names.insert(names.begin(), g.profile);
    std::vector<ProfileRow> rows;
    for (const std::string& name : names) {
        IniFile ini = g.ini;
        const bool read = SameProfile(name, g.profile) || ini.Load(ProfileFile(g.profileDir, name));
        rows.push_back({name, read ? ProfileSummary(ini) : "Could not be read"});
    }
    if (rows == g.profiles) return;
    g.profiles = std::move(rows);
    g.profilesChanged = true;
    Dirty();
}

// Before an action on the page: the newest settings (the headset panel may just have saved) are in the profile's file.
bool BeginProfileAction() {
    if (!g.dirty && FileTime(g.iniPath) != g.iniTime) Reload();
    g.profileError.clear();
    if (!ProfilesOn() && g.ini.Set("profile", "name", g.profile)) Changed();
    return StoreActive();
}

void SetProfileMode(ProfileMode mode) {
    g.profileMode = mode;
    g.askReset = false;
    g.nameError.clear();
    g.focusProfileName = mode == ProfileMode::New || mode == ProfileMode::Rename;
    Dirty();
}

bool HaveProfile(const std::string& name) {
    return std::any_of(g.profiles.begin(), g.profiles.end(), [&](const ProfileRow& p) { return SameProfile(p.name, name); });
}

// The profile that Delete puts in use: the first of the others, "" when there is none.
std::string NextProfile() {
    for (const ProfileRow& p : g.profiles)
        if (!SameProfile(p.name, g.profile)) return p.name;
    return {};
}

// Other settings show or hide rows above the list, and the restart note comes with the next poll of the game.
void HoldProfileList() { g.holdListUntil = Now() + 2.5; }

bool SwitchProfile(const std::string& name) {
    bool done = false;
    if (BeginProfileAction()) {
        g.profileError = UseProfile(g.profileDir, name, g.ini);
        done = g.profileError.empty();
        if (done) {
            g.profile = name;
            Changed();
            HoldProfileList();
        }
    }
    SetProfileMode(ProfileMode::Actions);
    RefreshProfiles();
    return done;
}

// Goes on in the profile the question named; the deleted one stays when that one cannot be read.
void DeleteActive() {
    const std::string old = g.profile, next = NextProfile();
    if (next.empty() || !SwitchProfile(next)) return;
    g.profileError = DeleteProfile(g.profileDir, old);
    RefreshProfiles();
    Dirty();
}

// The name in the field: for a copy of the settings in use, which is then in use, or for the profile in use.
void ApplyProfileName() {
    const std::string name = TrimName(g.profileName), old = g.profile;
    const bool rename = g.profileMode == ProfileMode::Rename;
    if (!rename && g.profileMode != ProfileMode::New) return;
    RefreshProfiles();
    g.nameError = ProfileNameProblem(name);
    if (g.nameError.empty() && !(rename && SameProfile(name, old)))
        for (const ProfileRow& p : g.profiles)
            if (SameProfile(p.name, name)) g.nameError = "There is already a profile " + p.name;
    if (g.nameError.empty() && BeginProfileAction()) {
        g.nameError = rename ? RenameProfile(g.profileDir, old, name) : StoreProfile(g.profileDir, name, g.ini);
        if (g.nameError.empty()) {
            g.profile = name;
            g.ini.Set("profile", "name", name);
            Changed();
            SetProfileMode(ProfileMode::Actions);
        }
    }
    RefreshProfiles();
    Dirty();
}

// The page's list. A choice counts once the list is closed, so the arrow keys pass over profiles without using them.
void SyncProfileList(Rml::ElementDocument* doc) {
    auto* list = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(doc->GetElementById("profile_list"));
    if (!list || list->IsSelectBoxVisible()) return;
    const std::string chosen = list->GetValue();
    if (!g.listedProfile.empty() && chosen != g.listedProfile) {
        if (HaveProfile(chosen) && !SameProfile(chosen, g.profile)) SwitchProfile(chosen);
        g.profilesChanged = true;  // also when it failed: the list goes back
    }
    if (!g.profilesChanged) return;
    g.profilesChanged = false;
    list->RemoveAll();
    for (const ProfileRow& p : g.profiles)
        list->Add("<span class=\"pname\">" + Rml::StringUtilities::EncodeRml(p.name) + "</span><span class=\"psum\">" +
                      Rml::StringUtilities::EncodeRml(p.summary) + "</span>",
                  p.name);
    for (const ProfileRow& p : g.profiles)
        if (SameProfile(p.name, g.profile)) list->SetValue(g.listedProfile = p.name);
}

void LoadLog() {
    g.log = ReadNewestLog(g.logDir);
    if (g.log.gridW && (g.log.gridW != g.logGridW || g.log.gridH != g.logGridH)) {
        g.manualW = (int)(g.logGridW = g.log.gridW);
        g.manualH = (int)(g.logGridH = g.log.gridH);
    }
    g.findings.clear();
    g.noGaze = false;
    for (const std::string& f : g.log.findings) {
        const bool warn = f.rfind("WARNING", 0) == 0;
        g.findings.push_back({warn, f.substr(warn ? 9 : 6)});
        if (f.rfind("Note: No valid gaze", 0) == 0) g.noGaze = true;
    }
    g.detected.clear();
    for (const std::string& l : g.log.detected) {
        const size_t c = l.find(": ");
        g.detected.push_back(c == std::string::npos ? KeyValue{"", l} : KeyValue{l.substr(0, c), l.substr(c + 2)});
    }
    // The end of the log for the Log page.
    std::vector<std::string> lines;
    if (g.log.found) {
        std::istringstream in(ReadFile(g.log.file));
        for (std::string l; std::getline(in, l);) {
            if (!l.empty() && l.back() == '\r') l.pop_back();
            lines.push_back(std::move(l));
        }
    }
    g.logTotal = lines.size();
    g.logLines.clear();
    for (size_t i = lines.size() > kLogLines ? lines.size() - kLogLines : 0; i < lines.size(); ++i) {
        const std::string& l = lines[i];
        // "[  time] WARNING: ..." and "[  time] Note: ..." (not lines that only mention them).
        const size_t t = l.find("] ");
        const std::string body = t == std::string::npos ? l : l.substr(t + 2);
        const char* cls = body.rfind("WARNING", 0) == 0 ? "warn" : body.rfind("Note:", 0) == 0 ? "note" : "";
        g.logLines.push_back({cls, l});
    }
    g.scrollLog = true;
    Dirty();
}

void CheckNow() {
    g.files = CheckFiles(g.home, g.s.openxr, g.s.dlss, g.s.nr);
    g.fileRows.clear();
    for (const Check& c : g.files.checks) {
        const char* cls = c.status == Status::Ok ? "ok" : c.status == Status::Info ? "info" : c.status == Status::Warning ? "warn" : "err";
        const char* mark = c.status == Status::Ok ? "OK" : c.status == Status::Info ? "--" : c.status == Status::Warning ? "!" : "X";
        g.fileRows.push_back({cls, mark, c.item, c.detail});
    }
    Dirty();
}

// The game's anti-aliasing, read again only when its settings file changed (or appeared, or went away).
void LoadGameAa(bool always = false) {
    const unsigned long long t = FileTime(g.gameFile);
    if (!always && t == g.gameFileTime) return;
    g.gameFileTime = t;
    g.gameAa = t ? ReadGameAa(g.gameFile) : GameAa{};
    Dirty();
}

// ---------------------------------------------------------------- updates (update.h)

bool HaveRelease() { return !g.release.version.empty(); }

// [update] check: the window looks for updates when it opens unless this is 0.
bool CheckOn() { return g.ini.GetOr("update", "check", "1") != "0"; }
// [update] prereleases: the check offers pre-releases too only when this is 1.
bool PreReleasesOn() { return g.ini.GetOr("update", "prereleases", "0") == "1"; }

void RefreshBackup() { g.haveBackup = UpdatesAvailableInThisBuild() && FindBackup(g.home, g.backup); }

template <class Work>
void StartJob(UpdateJob::Kind kind, Work work) {
    auto job = std::make_shared<UpdateJob>();
    job->kind = kind;
    g.job = job;
    std::thread([job, work, hwnd = g.hwnd] {
        work(*job);
        job->done = true;
        if (hwnd) PostMessageW(hwnd, WM_NULL, 0, 0);  // wakes the window's message loop
    }).detach();
    Dirty();
}

void StartCheck() {
    if (!UpdatesAvailableInThisBuild() || g.job) return;
    g.upd = "checking";
    g.updError.clear();
    StartJob(UpdateJob::Kind::Check, [pre = PreReleasesOn()](UpdateJob& job) {
        job.preReleases = pre;
        std::string body;
        if (!FetchReleases(body, job.error)) return;
        job.found = NewestRelease(body, CurrentVersion(), pre, job.release);
        if (!job.found && (body.empty() || body[0] != '[')) job.error = "GitHub's answer is not a list of releases";
    });
}

bool CanInstall() { return HaveRelease() && !g.job && !g.game && g.files.gameFolder; }

void StartInstall() {
    if (!CanInstall()) return;
    g.upd = "installing";
    g.updError.clear();
    g.updMessage.clear();
    g.shownStep = 0;
    StartJob(UpdateJob::Kind::Install, [release = g.release, home = g.home, hwnd = g.hwnd](UpdateJob& job) {
        unsigned long long lastStep = 0;
        job.result = InstallRelease(home, release, CurrentVersion(), [&](unsigned long long got) {
            job.got = got;
            if (got / 104858 != lastStep) {
                lastStep = got / 104858;
                if (hwnd) PostMessageW(hwnd, WM_NULL, 0, 0);
            }
        });
    });
}

void StartRestore() {
    if (!g.haveBackup || g.job || g.game) return;
    g.askBack = false;
    g.backError.clear();
    g.updMessage.clear();
    StartJob(UpdateJob::Kind::Restore, [backup = g.backup, home = g.home](UpdateJob& job) {
        job.result = RestoreBackup(home, backup, CurrentVersion());
    });
}

// The worker's outcome (and the download's progress) on the window's thread.
void PollJob() {
    if (!g.job) return;
    if (!g.job->done) {
        const unsigned long long step = g.job->got / 104858;
        if (step != g.shownStep) {
            g.shownStep = step;
            Dirty();
        }
        return;
    }
    const std::shared_ptr<UpdateJob> job = std::move(g.job);
    switch (job->kind) {
    case UpdateJob::Kind::Check:
        if (!job->error.empty()) {
            g.upd = "failed";
            g.updError = job->error;
        } else if (!job->found) {
            g.upd = "newest";
            g.release = {};
        } else {
            g.release = job->release;
            g.upd = g.ini.GetOr("update", "skip", "") == g.release.version ? "skipped" : "available";
        }
        // The pre-release switch changed during the check: its outcome is for the other choice.
        if (job->preReleases != PreReleasesOn()) StartCheck();
        break;
    case UpdateJob::Kind::Install:
        if (job->result.ok) {
            g.restartArgs = L"--tab 3 --updated " + fs::u8path(CurrentVersion()).wstring();
        } else {
            g.upd = "install_failed";
            g.updError = job->result.error;
        }
        break;
    case UpdateJob::Kind::Restore:
        if (job->result.ok) {
            // Going back from this version: it is not offered again (a newer one is). Returning to a newer one: offered again.
            if (CompareVersions(g.backup.version, CurrentVersion()) < 0) g.ini.Set("update", "skip", CurrentVersion());
            else if (g.ini.GetOr("update", "skip", "") == g.backup.version) g.ini.Set("update", "skip", "");
            g.dirty = true;
            g.restartArgs = L"--tab 3 --went-back " + fs::u8path(CurrentVersion()).wstring();
        } else {
            g.backError = job->result.error;
        }
        RefreshBackup();
        break;
    }
    Dirty();
}

// After an install or going back: the GUI now in place, started once this one has closed its window.
void StartReplacement() {
    const fs::path exe = g.home / L"qvfr_config.exe";
    std::wstring cmd = L"\"" + exe.wstring() + L"\" " + g.restartArgs;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, g.home.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        MessageBoxA(nullptr, "The mod's files are in place. Open the settings again (x64\\qvfr\\qvfr_config.exe).", kTitle,
                    MB_ICONINFORMATION);
    }
}

void Poll() {
    PollJob();
    PollRecording();
    const double now = Now();
    if (g.dirty && now - g.lastSave > 0.15) {
        if (g.ini.Save(g.iniPath)) {
            g.dirty = false;
            g.iniTime = FileTime(g.iniPath);
            if (!g.saveError.empty()) Dirty();
            g.saveError.clear();
        } else {
            if (g.saveError.empty()) Dirty();
            g.saveError = "Could not save qvfr.ini (retrying)";
        }
        g.lastSave = now;
    }
    if (now - g.lastPoll < 1.0) return;
    g.lastPoll = now;
    const bool game = GameRunning();
    if (game && !g.game) {
        g.atStart = g.ini;  // the game reads the restart keys at its start; close enough when the GUI sees it start
        g.start = Read(g.atStart);
        g.haveStart = true;
    }
    if (!game) g.haveStart = false;
    std::string restart;
    if (g.haveStart)
        for (const std::string& l : ChangedRestartKeys(g.atStart, g.ini)) restart += (restart.empty() ? "" : ", ") + l;
    if (game != g.game || restart != g.restart) {
        g.game = game;
        g.restart = restart;
        Dirty();
    }
    if (!g.dirty && FileTime(g.iniPath) != g.iniTime) Reload();  // edited outside the GUI
    if (g.storeProfile) StoreActive();
    if (g.page == 0 && FileTime(g.profileDir) != g.profilesTime) RefreshProfiles();
    LoadGameAa();
    unsigned long long lt = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(g.logDir, ec))
        if (e.path().extension() == L".log") lt = (std::max)(lt, FileTime(e.path()));
    if (lt != g.logTime) {
        g.logTime = lt;
        LoadLog();
    }
}

// ---------------------------------------------------------------- resolution preview

struct Res {
    unsigned gw = 0, gh = 0;  // SteamVR resolution per eye (from the log, or typed in)
    bool dfr = true;
    unsigned vw = 0, vh = 0;  // what the view crop leaves of it
    float sx = 0, sy = 0, offX = 0, offY = 0, m = 0;
    unsigned ow = 0, oh = 0, fw = 0, fh = 0;      // the views' sizes
    unsigned row = 0, roh = 0, rfw = 0, rfh = 0;  // what the game renders for them (smaller with DLSS upscaling)
    double total = 0, full = 0;
};

unsigned Scaled(unsigned size, float scale) { return (unsigned)std::lround((double)size * scale); }

Res Compute() {
    const Settings& s = g.s;
    Res r;
    r.gw = (unsigned)(std::max)(g.manualW, 16);
    r.gh = (unsigned)(std::max)(g.manualH, 16);
    r.dfr = g.previewDfr;
    r.vw = Scaled(r.gw, s.KeptWidth());
    r.vh = Scaled(r.gh, s.KeptHeight());
    r.sx = (std::min)(r.dfr ? s.focusX : s.fixedX, s.KeptWidth());
    r.sy = (std::min)(r.dfr ? s.focusY : s.fixedY, s.KeptHeight());
    r.offX = r.dfr ? s.focusOffsetX : s.fixedOffsetX;
    r.offY = r.dfr ? s.focusOffsetY : s.fixedOffsetY;
    r.m = s.smoothen;
    r.ow = (unsigned)std::lround(s.peripheral * r.vw);
    r.oh = (unsigned)std::lround(s.peripheral * r.vh);
    r.fw = (unsigned)std::lround(r.sx * s.focusMultiplier * r.gw);
    r.fh = (unsigned)std::lround(r.sy * s.focusMultiplier * r.gh);
    r.row = Scaled(r.ow, s.dlssOuterScale);
    r.roh = Scaled(r.oh, s.dlssOuterScale);
    r.rfw = Scaled(r.fw, s.dlssFocusScale);
    r.rfh = Scaled(r.fh, s.dlssFocusScale);
    r.total = (double)r.row * r.roh + (double)r.rfw * r.rfh;
    r.full = (double)r.gw * r.gh;
    return r;
}

// The view crop in the preview, the left eye: its temple side is on the left. Shares of the whole eye.
float CropLeft() { return g.s.crop ? g.s.cropOuter / 100.0f : 0.0f; }
float CropTop() { return g.s.crop ? g.s.cropTop / 100.0f : 0.0f; }
// Where a focus area of `size` starts that stays inside the view.
float Inside(float at, float size, float from, float kept) { return std::clamp(at, from, (std::max)(from, from + kept - size)); }

// The rendered size and the view's when DLSS upscales, else the size alone. Barlow Condensed (the preview's labels) has
// no arrow, so they pass their own separator.
std::string SizeText(unsigned rw, unsigned rh, unsigned w, unsigned h, const char* same = "", const char* to = "\xE2\x86\x92") {
    if (rw == w && rh == h) return Fmt("%u x %u%s", w, h, same);
    return Fmt("%u x %u %s %u x %u", rw, rh, to, w, h);
}

void RefreshDlss() {
    const Res r = Compute();
    const Settings& s = g.s;
    g.dlssViews.clear();
    auto add = [&](DlssView id, const char* name, const char* desc, float Settings::* scale, const std::string& preset,
                   unsigned w, unsigned h) {
        DlssViewRow v;
        v.id = (int)id;
        v.name = name;
        v.desc = desc;
        v.size = SizeText(Scaled(w, s.*scale), Scaled(h, s.*scale), w, h, ", no upscaling");
        v.preset = preset;
        v.mode = DlssModeIndex(s.*scale);
        if (v.mode < 0) v.custom = Fmt("Custom %d%%", (int)std::lround(s.*scale * 100));
        v.restart = g.game && g.haveStart && !LiveDlssModes(g.start) &&
                    std::lround(g.start.*scale * 100) != std::lround(s.*scale * 100);
        g.dlssViews.push_back(std::move(v));
    };
    if (s.quad) {
        add(DlssView::Focus, "Focus", "The sharp area you look at", &Settings::dlssFocusScale, s.dlssFocusPreset, r.fw, r.fh);
        add(DlssView::Peripheral, "Periphery", "The whole field of view", &Settings::dlssOuterScale, s.dlssOuterPreset, r.ow, r.oh);
    } else {
        add(DlssView::Stereo, "Image", "The image of each eye", &Settings::dlssScale, s.dlssPreset, r.vw, r.vh);
    }
}

// Grid lines whose spacing shows the pixel density (denser = sharper), as a decorator for data-style-decorator.
std::string Lines(float step, const char* color) {
    return Fmt("repeating-linear-gradient(90deg, %s 0dp, %s 1dp, #00000000 1dp, #00000000 %.1fdp), "
               "repeating-linear-gradient(180deg, %s 0dp, %s 1dp, #00000000 1dp, #00000000 %.1fdp)",
               color, color, step, color, color, step);
}

// ---------------------------------------------------------------- data model: the pages bind to these names

int Pct(float v) { return (int)std::lround(v * 100); }

float VarFloat(const Rml::Variant& v) {
    float f = 0;
    v.GetInto(f);
    return f;
}

void BindModel(Rml::Context* ctx) {
    Rml::DataModelConstructor c = ctx->CreateDataModel("s");
    if (auto h = c.RegisterStruct<Finding>()) {
        h.RegisterMember("warn", &Finding::warn);
        h.RegisterMember("text", &Finding::text);
    }
    if (auto h = c.RegisterStruct<KeyValue>()) {
        h.RegisterMember("key", &KeyValue::key);
        h.RegisterMember("value", &KeyValue::value);
    }
    if (auto h = c.RegisterStruct<FileRow>()) {
        h.RegisterMember("cls", &FileRow::cls);
        h.RegisterMember("mark", &FileRow::mark);
        h.RegisterMember("item", &FileRow::item);
        h.RegisterMember("detail", &FileRow::detail);
    }
    if (auto h = c.RegisterStruct<LogLine>()) {
        h.RegisterMember("cls", &LogLine::cls);
        h.RegisterMember("text", &LogLine::text);
    }
    if (auto h = c.RegisterStruct<DlssViewRow>()) {
        h.RegisterMember("id", &DlssViewRow::id);
        h.RegisterMember("name", &DlssViewRow::name);
        h.RegisterMember("desc", &DlssViewRow::desc);
        h.RegisterMember("size", &DlssViewRow::size);
        h.RegisterMember("preset", &DlssViewRow::preset);
        h.RegisterMember("custom", &DlssViewRow::custom);
        h.RegisterMember("mode", &DlssViewRow::mode);
        h.RegisterMember("restart", &DlssViewRow::restart);
    }
    if (auto h = c.RegisterStruct<DlssModeRow>()) {
        h.RegisterMember("name", &DlssModeRow::name);
        h.RegisterMember("bar", &DlssModeRow::bar);
        h.RegisterMember("pct", &DlssModeRow::pct);
    }
    c.RegisterArray<std::vector<DlssViewRow>>();
    c.RegisterArray<std::vector<DlssModeRow>>();
    c.RegisterArray<std::vector<Finding>>();
    c.RegisterArray<std::vector<KeyValue>>();
    c.RegisterArray<std::vector<FileRow>>();
    c.RegisterArray<std::vector<LogLine>>();

    // --- "Game restart needed" next to a setting: only while the game runs and when the setting differs from the
    // value the game started with (sizes compare as the effective values, so a preset change counts too).
    using Diff = bool (*)(const Settings&, const Settings&);
    auto rs = [&](const char* name, Diff diff) {
        c.BindFunc(name, [diff](Rml::Variant& v) { v = g.game && g.haveStart && diff(g.start, g.s); });
    };
    rs("rs_quad", [](const Settings& a, const Settings& b) { return a.quad != b.quad; });
    rs("rs_path", [](const Settings& a, const Settings& b) { return a.openxr != b.openxr; });
    rs("rs_preset", [](const Settings& a, const Settings& b) { return a.presetText != b.presetText || a.Custom() != b.Custom(); });
    rs("rs_focus_mult", [](const Settings& a, const Settings& b) { return Pct(a.focusMultiplier) != Pct(b.focusMultiplier); });
    rs("rs_peripheral", [](const Settings& a, const Settings& b) { return Pct(a.peripheral) != Pct(b.peripheral); });
    rs("rs_focus_x", [](const Settings& a, const Settings& b) { return Pct(a.focusX) != Pct(b.focusX); });
    rs("rs_focus_y", [](const Settings& a, const Settings& b) { return Pct(a.focusY) != Pct(b.focusY); });
    rs("rs_fixed_x", [](const Settings& a, const Settings& b) { return Pct(a.fixedX) != Pct(b.fixedX); });
    rs("rs_fixed_y", [](const Settings& a, const Settings& b) { return Pct(a.fixedY) != Pct(b.fixedY); });
    rs("rs_crop", [](const Settings& a, const Settings& b) {
        return a.crop != b.crop || (b.crop && (a.cropTop != b.cropTop || a.cropBottom != b.cropBottom ||
                                               a.cropOuter != b.cropOuter || a.cropInner != b.cropInner));
    });
    rs("rs_csv", [](const Settings& a, const Settings& b) { return a.csvAlways != b.csvAlways; });

    // --- Settings. A fraction as an integer percentage; the slider writes the fraction. The setters skip the value
    // already shown: the inputs report their value when the page binds them, which would otherwise write every preset
    // value as an override.
    auto pct = [&](const char* name, float Settings::* field, const char* sec, const char* key) {
        c.BindFunc(name, [field](Rml::Variant& v) { v = Pct(g.s.*field); }, [field, sec, key](const Rml::Variant& v) {
            const int p = (int)std::lround(VarFloat(v));
            if (p != Pct(g.s.*field)) Set(sec, key, Num(p / 100.0f));
        });
    };
    pct("focus_mult", &Settings::focusMultiplier, "quad", "focus_multiplier");
    pct("peripheral", &Settings::peripheral, "quad", "peripheral_multiplier");
    pct("focus_x", &Settings::focusX, "quad", "horizontal_focus_section");
    pct("focus_y", &Settings::focusY, "quad", "vertical_focus_section");
    pct("fixed_x", &Settings::fixedX, "quad", "horizontal_fixed_section");
    pct("fixed_y", &Settings::fixedY, "quad", "vertical_fixed_section");
    pct("smoothen", &Settings::smoothen, "quad", "smoothen_focus_view_edges");
    pct("focus_sharpening_strength", &Settings::focusSharpeningStrength, "quad", "focus_sharpening_strength");
    c.BindFunc("focus_sharpening_filter", [](Rml::Variant& v) { v = Rml::String(g.s.focusSharpeningFilter); },
               [](const Rml::Variant& v) {
                   const Rml::String t = v.Get<Rml::String>();
                   if (t != g.s.focusSharpeningFilter) Set("quad", "focus_sharpening_filter", t);
               });
    pct("offset_x", &Settings::focusOffsetX, "quad", "horizontal_focus_offset");
    pct("offset_y", &Settings::focusOffsetY, "quad", "vertical_focus_offset");
    pct("fixed_offset_x", &Settings::fixedOffsetX, "quad", "horizontal_fixed_offset");
    pct("fixed_offset_y", &Settings::fixedOffsetY, "quad", "vertical_fixed_offset");
    auto given = [&](const char* name, bool Settings::* field) { c.BindFunc(name, [field](Rml::Variant& v) { v = g.s.*field; }); };
    given("peripheral_given", &Settings::givenPeripheral);
    given("focus_x_given", &Settings::givenFocusX);
    given("focus_y_given", &Settings::givenFocusY);
    given("fixed_x_given", &Settings::givenFixedX);
    given("fixed_y_given", &Settings::givenFixedY);
    auto toggle = [&](const char* name, bool (*get)(), void (*set)(bool)) {
        c.BindFunc(name, [get](Rml::Variant& v) { v = get(); }, [get, set](const Rml::Variant& v) {
            if (v.Get<bool>() != get()) set(v.Get<bool>());
        });
    };
    toggle("quad", [] { return g.s.quad; }, [](bool on) {
        WriteQuad(g.ini, on);
        Changed();
    });
    toggle("fps_enabled", [] { return g.s.fpsHud.enabled; }, [](bool on) { Set("fps_hud", "enabled", on ? "1" : "0"); });
    toggle("fps_details", [] { return g.s.fpsHud.details; }, [](bool on) { Set("fps_hud", "details", on ? "1" : "0"); });
    toggle("fps_hotkey", [] { return g.s.fpsHud.hotkey; }, [](bool on) { Set("fps_hud", "hotkey", on ? "1" : "0"); });
    toggle("fps_gaze_fade", [] { return g.s.fpsHud.gazeFade; },
           [](bool on) { Set("fps_hud", "gaze_fade", on ? "1" : "0"); });
    c.BindFunc("fps_scale", [](Rml::Variant& v) { v = (int)std::lround(g.s.fpsHud.scale * 100); },
               [](const Rml::Variant& v) {
                   const int n = std::clamp((int)std::lround(VarFloat(v)), 50, 200);
                   if (n != (int)std::lround(g.s.fpsHud.scale * 100)) Set("fps_hud", "scale", Num(n / 100.0f));
               });
    c.BindFunc("panel_size", [](Rml::Variant& v) { v = (int)std::lround(g.s.panelWidthM / kPanelWidthM * 100); },
               [](const Rml::Variant& v) {
                   const int n = std::clamp((int)std::lround(VarFloat(v)), presets::kPanelSizeMin, presets::kPanelSizeMax);
                   if (n != std::clamp((int)std::lround(g.s.panelWidthM / kPanelWidthM * 100), presets::kPanelSizeMin,
                                       presets::kPanelSizeMax))
                       Set("panel", "width_m", Num(kPanelWidthM * n / 100));
               });
    c.BindFunc("fps_position", [](Rml::Variant& v) { v = g.s.fpsHud.position; }, [](const Rml::Variant& v) {
        const int p = std::clamp(v.Get<int>(), 0, (int)hud::Custom - 1);
        if (p != g.s.fpsHud.position) Set("fps_hud", "position", hud::kPositionNames[p]);
    });
    // The place of the overlay: the view drawn on the page is kViewRight x kViewUp degrees to each side of straight
    // ahead. Dragging, the arrow keys and the sliders move the overlay's centre.
    c.BindFunc("place_x", [](Rml::Variant& v) { v = OverlayRight(); }, [](const Rml::Variant& v) {
        PlaceOverlay((int)std::lround(VarFloat(v)), OverlayUp());
    });
    c.BindFunc("place_y", [](Rml::Variant& v) { v = OverlayUp(); }, [](const Rml::Variant& v) {
        PlaceOverlay(OverlayRight(), (int)std::lround(VarFloat(v)));
    });
    c.BindFunc("place_dist", [](Rml::Variant& v) { v = (int)std::lround(g.s.fpsHud.distanceM * 100); },
               [](const Rml::Variant& v) {
                   const int n = std::clamp((int)std::lround(VarFloat(v)), 30, 150);
                   if (n != (int)std::lround(g.s.fpsHud.distanceM * 100)) Set("fps_hud", "distance_m", Num(n / 100.0f));
               });
    c.BindFunc("place_dist_text", [](Rml::Variant& v) { v = Fmt("%.2f m", g.s.fpsHud.distanceM); });
    c.BindFunc("place_x_text", [](Rml::Variant& v) {
        const int x = OverlayRight();
        v = x ? Fmt("%d\xC2\xB0 %s", std::abs(x), x < 0 ? "left" : "right") : std::string("Centre");
    });
    c.BindFunc("place_y_text", [](Rml::Variant& v) {
        const int y = OverlayUp();
        v = y ? Fmt("%d\xC2\xB0 %s", std::abs(y), y < 0 ? "down" : "up") : std::string("Centre");
    });
    // The pictures are 880 x 390 (full) and 748 x 60 (minimal) px; 880 px are 0.2 m wide at kDistanceM.
    c.BindFunc("place_w", [](Rml::Variant& v) {
        v = Fmt("%.2f%%", OverlayDegrees(g.s.fpsHud.details ? 880.0f : 748.0f) / (2 * kViewRight) * 100);
    });
    c.BindFunc("place_h", [](Rml::Variant& v) {
        v = Fmt("%.2f%%", OverlayDegrees(g.s.fpsHud.details ? 390.0f : 60.0f) / (2 * kViewUp) * 100);
    });
    c.BindFunc("place_left", [](Rml::Variant& v) {
        const float w = OverlayDegrees(g.s.fpsHud.details ? 880.0f : 748.0f);
        v = Fmt("%.2f%%", (hud::AnglesOf(g.s.fpsHud).right - w / 2 + kViewRight) / (2 * kViewRight) * 100);
    });
    c.BindFunc("place_top", [](Rml::Variant& v) {
        const float h = OverlayDegrees(g.s.fpsHud.details ? 390.0f : 60.0f);
        v = Fmt("%.2f%%", (kViewUp - hud::AnglesOf(g.s.fpsHud).up - h / 2) / (2 * kViewUp) * 100);
    });
    c.BindEventCallback("place_grab", [](Rml::DataModelHandle, Rml::Event& e, const Rml::VariantList&) {
        g.grabMouse = e.GetUnprojectedMouseScreenPos();
        const hud::Angles a = hud::AnglesOf(g.s.fpsHud);
        g.grabRight = a.right;
        g.grabUp = a.up;
        if (Rml::Element* o = e.GetCurrentElement()) {
            g.grabCentre = o->GetAbsoluteOffset(Rml::BoxArea::Border) + o->GetBox().GetSize(Rml::BoxArea::Border) * 0.5f;
            g.grabReach = (std::max)((g.grabMouse - g.grabCentre).Magnitude(), 1.0f);
            g.grabScale = g.s.fpsHud.scale;
            g.grabCorner = e.GetTargetElement() && e.GetTargetElement()->IsClassSet("ovh");
        }
    });
    c.BindEventCallback("place_drag", [](Rml::DataModelHandle, Rml::Event& e, const Rml::VariantList&) {
        if (g.grabCorner) {  // the size follows the mouse's distance from the centre, which stays
            const float reach = (e.GetUnprojectedMouseScreenPos() - g.grabCentre).Magnitude();
            const int n = std::clamp((int)std::lround(g.grabScale * reach / g.grabReach * 20) * 5, 50, 200);
            if (n != (int)std::lround(g.s.fpsHud.scale * 100)) Set("fps_hud", "scale", Num(n / 100.0f));
            return;
        }
        Rml::Element* view = e.GetCurrentElement() ? e.GetCurrentElement()->GetParentNode() : nullptr;
        if (!view || view->GetClientWidth() <= 0 || view->GetClientHeight() <= 0) return;
        const Rml::Vector2f d = e.GetUnprojectedMouseScreenPos() - g.grabMouse;
        // Straight ahead holds within 1.5 degrees.
        auto snap = [](float deg) { return std::fabs(deg) < 1.5f ? 0 : (int)std::lround(deg); };
        PlaceOverlay(snap(g.grabRight + d.x / view->GetClientWidth() * 2 * kViewRight),
                     snap(g.grabUp - d.y / view->GetClientHeight() * 2 * kViewUp));
    });
    c.BindEventCallback("place_key", [](Rml::DataModelHandle, Rml::Event& e, const Rml::VariantList&) {
        const int k = e.GetParameter<int>("key_identifier", 0);
        const int x = k == Rml::Input::KI_LEFT ? -1 : k == Rml::Input::KI_RIGHT ? 1 : 0;
        const int y = k == Rml::Input::KI_DOWN ? -1 : k == Rml::Input::KI_UP ? 1 : 0;
        if (!x && !y) return;
        PlaceOverlay(OverlayRight() + x, OverlayUp() + y);
        e.StopPropagation();
    });
    c.BindEventCallback("place_wheel", [](Rml::DataModelHandle, Rml::Event& e, const Rml::VariantList&) {
        const float d = e.GetParameter<float>("wheel_delta_y", 0);
        const int now = (int)std::lround(g.s.fpsHud.scale * 100), n = std::clamp(now + (d < 0 ? 5 : d > 0 ? -5 : 0), 50, 200);
        if (n != now) Set("fps_hud", "scale", Num(n / 100.0f));
        e.StopPropagation();  // the page does not scroll
    });
    c.BindEventCallback("place_reset", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        const hud::Settings d;
        g.ini.Set("fps_hud", "position", hud::kPositionNames[d.position]);
        g.ini.Set("fps_hud", "distance_m", Num(d.distanceM));
        g.ini.Set("fps_hud", "scale", Num(d.scale));
        Changed();
    });
    toggle("focus_sharpening", [] { return g.s.focusSharpening; },
           [](bool on) { Set("quad", "focus_sharpening", on ? "1" : "0"); });
    toggle("follow", [] { return g.s.followGaze; }, [](bool on) { Set("quad", "follow_gaze", on ? "1" : "0"); });
    // The shortcuts the player can change, each as <name>_mod ("" for none), _key, _text, _rec (recording), _held (the
    // modifier held while recording) and _problem.
    auto shortcut = [&](const std::string& name, Shortcut which, auto mod, auto key) {
        c.BindFunc(name + "_mod", [mod](Rml::Variant& v) { v = mod() ? keys::Name(mod()) : std::string(); });
        c.BindFunc(name + "_key", [key](Rml::Variant& v) { v = key() ? keys::Name(key()) : std::string("None"); });
        c.BindFunc(name + "_text", [mod, key](Rml::Variant& v) { v = keys::Text(mod(), key()); });
        c.BindFunc(name + "_rec", [which](Rml::Variant& v) { v = g.rec.on && g.rec.which == which; });
        c.BindFunc(name + "_held", [](Rml::Variant& v) { v = g.rec.held.empty() ? std::string() : keys::Name(g.rec.held.back()); });
        c.BindFunc(name + "_problem", [which](Rml::Variant& v) { v = g.rec.problemOf == which ? g.rec.problem : std::string(); });
    };
    shortcut("panel", Shortcut::Panel, [] { return g.s.panelMod; }, [] { return g.s.panelKey; });
    shortcut("overlay", Shortcut::Overlay, [] { return g.s.fpsHud.modifier; }, [] { return g.s.fpsHud.key; });
    c.BindEventCallback("press_keys", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty()) return;
        const Shortcut which = args[0].Get<Rml::String>() == "overlay" ? Shortcut::Overlay : Shortcut::Panel;
        if (g.rec.on && g.rec.which == which) {
            g.rec.problem.clear();
            StopRecording();
        } else {
            StartRecording(which);
        }
    });
    // The hotkeys of the Debug card; the label has the key of the ini, or the one that turning it on sets.
    auto hotkey = [&](const char* name, int Settings::* field, const char* sec, const char* key, int vk) {
        c.BindFunc(name, [field](Rml::Variant& v) { v = g.s.*field != 0; },
                   [field, sec, key, vk](const Rml::Variant& v) {
                       const bool on = v.Get<bool>();
                       if (on == (g.s.*field != 0)) return;
                       WriteHotkey(g.ini, sec, key, on ? vk : 0);
                       Changed();
                   });
        c.BindFunc(std::string(name) + "_key", [field, vk](Rml::Variant& v) {
            const int k = g.s.*field ? g.s.*field : vk;
            v = k >= VK_F1 && k <= VK_F24 ? Fmt("F%d", k - VK_F1 + 1) : Fmt("key 0x%02X", k);
        });
    };
    hotkey("gaze_hotkey", &Settings::gazeKey, "debug", "gaze_key", kGazeHotkey);
    hotkey("bench_hotkey", &Settings::benchKey, "benchmark", "key", kBenchHotkey);
    hotkey("shot_hotkey", &Settings::shotKey, "quad", "shot_key", kShotHotkey);
    toggle("gaze_overlay", [] { return g.s.overlay; }, [](bool on) { Set("debug", "overlay", on ? "1" : "0"); });
    toggle("warning_box", [] { return g.s.warningBox; }, [](bool on) { Set("log", "warning_box", on ? "1" : "0"); });
    // --- View crop.
    toggle("crop", [] { return g.s.crop; }, [](bool on) { Set("crop", "enabled", on ? "1" : "0"); });
    auto side = [&](const char* name, int Settings::* field, const char* key) {
        c.BindFunc(name, [field](Rml::Variant& v) { v = g.s.*field; }, [field, key](const Rml::Variant& v) {
            const int p = (int)std::lround(VarFloat(v));
            if (p != g.s.*field) Set("crop", key, std::to_string(p));
        });
    };
    side("crop_top", &Settings::cropTop, "top");
    side("crop_bottom", &Settings::cropBottom, "bottom");
    side("crop_outer", &Settings::cropOuter, "outer");
    side("crop_inner", &Settings::cropInner, "inner");
    // --- Tweaks.
    toggle("four_views", [] { return g.s.fourViews; }, [](bool on) { Set("debug", "mvr_four_views", on ? "3" : "0"); });
    toggle("mirrors_half", [] { return g.s.mirrorsHalf; }, [](bool on) { Set("quad", "mirrors_every", on ? "2" : "1"); });
    toggle("displays_after_dlss", [] { return g.s.displaysAfterDlss; },
           [](bool on) { Set("dlaa", "displays_after_dlss", on ? "1" : "0"); });
    toggle("sun_effects", [] { return g.s.sunEffects; }, [](bool on) { Set("debug", "sun_effects", on ? "1" : "0"); });
    toggle("reflections", [] { return g.s.steadyReflections; }, [](bool on) {
        WriteReflections(g.ini, on);
        Changed();
    });
    toggle("live_track_fix", [] { return g.s.liveTrackFix; }, [](bool on) { Set("debug", "live_track_fix", on ? "1" : "0"); });
    toggle("taa_fix", [] { return g.s.taaFix; }, [](bool on) {
        WriteTaaFix(g.ini, on);
        Changed();
    });
    toggle("mip_bias", [] { return g.s.mipBias; }, [](bool on) { Set("dlaa", "mip_bias", on ? "1" : "0"); });
    toggle("csv", [] { return g.s.csvAlways; }, [](bool on) { Set("timing", "csv_always", on ? "1" : "0"); });
    toggle("cpu_isolate", [] { return g.s.cpuIsolateMain; }, [](bool on) { Set("cpu", "isolate_main_thread", on ? "1" : "0"); });
    c.BindFunc("hold_tenths", [](Rml::Variant& v) { v = (int)std::lround(g.s.gazeHoldS * 10); },
               [](const Rml::Variant& v) {
                   const int t = (int)std::lround(VarFloat(v));
                   if (t != (int)std::lround(g.s.gazeHoldS * 10)) Set("quad", "gaze_hold_s", Num(t / 10.0f));
               });
    c.BindFunc("hold_text", [](Rml::Variant& v) { v = Fmt("%.1f s", std::round(g.s.gazeHoldS * 10) / 10.0f); });
    c.BindFunc("path", [](Rml::Variant& v) { v = Rml::String(g.s.openxr ? "openxr" : "openvr"); },
               [](const Rml::Variant& v) {
                   const Rml::String p = v.Get<Rml::String>();
                   if ((p == "openxr") != g.s.openxr) Set("runtime", "path", p);
               });
    // --- Mode: Multi-View Rendering ([mvr], docs/mvr.md).
    toggle("mvr", [] { return g.s.mvr; }, [](bool on) {
        if (!g.s.quad) {  // MVR runs only with quad views: the switch goes back
            Dirty();
            return;
        }
        static std::string last = "mvr";  // a tester's mode=instancing comes back with the switch
        const std::string now = g.ini.GetOr("mvr", "mode", "mvr");
        if (now != "off") last = now;
        Set("mvr", "mode", on ? last : "off");
    });
    rs("rs_mvr", [](const Settings& a, const Settings& b) { return a.mvr != b.mvr; });
    // --- Frame generation ([framegen]): live, but it starts with the game.
    rs("rs_framegen", [](const Settings& a, const Settings& b) { return a.framegen == "off" && b.framegen != "off"; });
    c.BindFunc("framegen", [](Rml::Variant& v) { v = Rml::String(g.s.framegen); }, [](const Rml::Variant& v) {
        const Rml::String m = v.Get<Rml::String>();
        if (m != g.s.framegen) Set("framegen", "mode", m);
    });
    c.BindFunc("framegen_below", [](Rml::Variant& v) { v = g.s.framegenBelow; }, [](const Rml::Variant& v) {
        const int n = std::clamp((int)std::lround(VarFloat(v)), 50, 98);
        if (n != g.s.framegenBelow) Set("framegen", "auto_below_percent", std::to_string(n));
    });
    toggle("framegen_flow", [] { return g.s.framegenFlow; }, [](bool on) { Set("framegen", "optical_flow", on ? "1" : "0"); });
    // --- Rendering: NVIDIA DLSS ([dlaa], docs/dlaa.md). The DLL row on the Files page depends on it. DLSS5 runs on
    // DLSS's motion vectors and depth, so DLSS off turns it off too and DLSS5 on turns DLSS on.
    toggle("dlss", [] { return g.s.dlss; }, [](bool on) {
        WriteDlss(g.ini, on);
        Changed();
        CheckNow();
    });
    rs("rs_dlss", [](const Settings& a, const Settings& b) { return a.dlss != b.dlss; });
    c.BindFunc("upscaler", [](Rml::Variant& v) { v = Rml::String(g.s.upscaler); }, [](const Rml::Variant& v) {
        const Rml::String u = v.Get<Rml::String>();
        if (u != g.s.upscaler) Set("dlaa", "upscaler", u);
    });
    c.BindFunc("fsr_sharpness", [](Rml::Variant& v) { v = (int)std::lround(g.s.fsrSharpness * 100); },
               [](const Rml::Variant& v) {
                   const int n = std::clamp((int)std::lround(VarFloat(v)), 0, 100);
                   if (n != (int)std::lround(g.s.fsrSharpness * 100)) Set("dlaa", "fsr_sharpness", Num(n / 100.0f));
               });
    // AMD's runtime picks FSR 4 where the card has it, else 3.1; fsr_version=3 asks for 3.1. Read at the game's start.
    c.BindFunc("fsr_version", [](Rml::Variant& v) { v = g.s.fsrVersion; }, [](const Rml::Variant& v) {
        const int n = VarFloat(v) == 3 ? 3 : 0;
        if (n != g.s.fsrVersion) Set("dlaa", "fsr_version", std::to_string(n));
    });
    rs("rs_fsr_version", [](const Settings& a, const Settings& b) { return a.fsrVersion != b.fsrVersion; });
    c.BindFunc("fsr_dll", [](Rml::Variant& v) { v = g.files.fsr; });
    // DLSS5 itself is live, but the DLSS it turned on starts with the game.
    rs("rs_nr", [](const Settings& a, const Settings& b) { return b.nr && a.dlss != b.dlss; });
    // One row per kind of view (RefreshDlss), each with the same tiles.
    for (const DlssMode& m : kDlssModes)
        g.dlssModes.push_back({m.name, Fmt("%.0f%%", m.scale * m.scale * 100), (int)std::lround(m.scale * 100)});
    RefreshDlss();
    c.Bind("dlss_views", &g.dlssViews);
    c.Bind("dlss_modes", &g.dlssModes);
    c.BindEventCallback("dlss_mode", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.size() < 2) return;
        const int view = args[0].Get<int>(), mode = args[1].Get<int>();
        if (view < 0 || view > (int)DlssView::Stereo || mode < 0 || mode >= (int)std::size(kDlssModes)) return;
        WriteDlssScale(g.ini, (DlssView)view, kDlssModes[mode].scale);
        Changed();
    });
    c.BindEventCallback("dlss_preset", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.size() < 2) return;
        const int view = args[0].Get<int>();
        if (view < 0 || view > (int)DlssView::Stereo) return;
        WriteDlssPreset(g.ini, (DlssView)view, args[1].Get<Rml::String>());
        Changed();
    });
    // What the game renders per eye with these modes, and without upscaling.
    c.BindFunc("dlss_mpx", [](Rml::Variant& v) {
        const Res r = Compute();
        const double stereo = (double)Scaled(r.gw, g.s.dlssScale) * Scaled(r.gh, g.s.dlssScale);
        v = Fmt("%.1f", (g.s.quad ? r.total : stereo) / 1e6);
    });
    c.BindFunc("dlss_full_mpx", [](Rml::Variant& v) {
        const Res r = Compute();
        v = Fmt("%.1f", (g.s.quad ? (double)r.ow * r.oh + (double)r.fw * r.fh : r.full) / 1e6);
    });
    // --- Rendering: DLSS5 ([nr], dlaa-plan D7): the options of the settings panel's DLSS5 tab (proxy panel.cpp),
    // with its ranges and value formats. All live.
    toggle("nr", [] { return g.s.nr; }, [](bool on) {
        WriteNr(g.ini, on);
        Changed();
        CheckNow();
    });
    c.BindFunc("nr_files", [](Rml::Variant& v) { v = g.files.nrModel && g.files.nrForwarder; });
    c.BindFunc("nr_model", [](Rml::Variant& v) { v = g.files.nrModel; });
    c.BindFunc("nr_missing", [](Rml::Variant& v) {
        v = Rml::String(!g.files.nrModel && !g.files.nrForwarder ? "nvngx_dlssnr.dll and nvngx.dll_qvfr_nr.dll are"
                        : !g.files.nrModel                       ? "nvngx_dlssnr.dll is"
                                                                 : "nvngx.dll_qvfr_nr.dll is");
    });
    // A slider over a fraction in hundredths (lo..hi), its text from the fraction. The value shown is clamped to the
    // slider's range, and only a value other than the one shown is written (the slider reports it when bound).
    auto hundredths = [&](const char* name, float Settings::* field, int lo, int hi, const char* key, const char* fmt,
                          float textScale = 1) {
        auto shown = [field, lo, hi] { return std::clamp((int)std::lround(g.s.*field * 100), lo, hi); };
        c.BindFunc(name, [shown](Rml::Variant& v) { v = shown(); }, [shown, key](const Rml::Variant& v) {
            const int p = (int)std::lround(VarFloat(v));
            if (p != shown()) Set("nr", key, Num(p / 100.0f));
        });
        c.BindFunc(std::string(name) + "_text", [field, fmt, textScale](Rml::Variant& v) { v = Fmt(fmt, g.s.*field * textScale); });
    };
    hundredths("nr_intensity", &Settings::nrIntensity, 0, 100, "intensity", "%.2f");
    hundredths("nr_strength", &Settings::nrStrength, 0, 300, "strength", "%.1fx");
    hundredths("nr_local_tone", &Settings::nrLocalTone, 0, 200, "local_tone", "%.2f");
    hundredths("nr_local_structure", &Settings::nrLocalStructure, 0, 200, "local_structure", "%.2f");
    hundredths("nr_outer_area", &Settings::nrOuterArea, 50, 100, "outer_area", "%.0f", 100);
    auto choice = [&](const char* name, int Settings::* field, const char* key) {
        c.BindFunc(name, [field](Rml::Variant& v) { v = g.s.*field; }, [field, key](const Rml::Variant& v) {
            const int i = v.Get<int>();
            if (i != g.s.*field) Set("nr", key, std::to_string(i));
        });
    };
    choice("nr_style", &Settings::nrStyle, "style");
    choice("nr_preset", &Settings::nrPreset, "preset");
    toggle("nr_auto_mask", [] { return g.s.nrAutoMask; }, [](bool on) { Set("nr", "auto_mask", on ? "1" : "0"); });
    toggle("nr_outer", [] { return g.s.nrOuter; }, [](bool on) { Set("nr", "outer", on ? "1" : "0"); });
    // outer_resolution as 1 / step, written like the panel does (1, 0.5, 0.333).
    c.BindFunc("nr_outer_step", [](Rml::Variant& v) { v = g.s.nrOuterStep; }, [](const Rml::Variant& v) {
        const int i = std::clamp(v.Get<int>(), 1, 3);
        if (i != g.s.nrOuterStep) Set("nr", "outer_resolution", Fmt("%.3g", 1.0 / i));
    });
    c.BindFunc("nr_outer_separate", [](Rml::Variant& v) { v = g.s.nrOuterSeparate; }, [](const Rml::Variant& v) {
        if (v.Get<bool>() != g.s.nrOuterSeparate) Set("nr", "outer_atlas", v.Get<bool>() ? "separate" : "shared");
    });
    c.BindFunc("dlss_dll", [](Rml::Variant& v) { v = g.files.dlss; });
    // From the newest log's Detected block: the game drew on the track without its TAA (the proxy's Game TAA line,
    // from what the game does, not from its settings file).
    auto detected = [](const char* key) -> std::string {
        for (const KeyValue& kv : g.detected)
            if (kv.key == key) return kv.value;
        return {};
    };
    c.BindFunc("fsr_on", [](Rml::Variant& v) { v = g.s.upscaler == "fsr"; });
    // The proxy's DLAA line: NGX gave no DLSS on this graphics card or with this driver.
    c.BindFunc("dlss_refused", [detected](Rml::Variant& v) {
        const std::string d = detected("DLAA");
        v = g.s.upscaler == "dlss" && (d.rfind("off: NVIDIA NGX", 0) == 0 || d.rfind("off: DLSS not available", 0) == 0 ||
                                       d.rfind("off: DLSS needs a newer", 0) == 0);
    });
    // The proxy's line when the graphics card has neither NVIDIA Multi-View Rendering nor what instancing needs.
    c.BindFunc("mvr_refused", [detected](Rml::Variant& v) {
        v = detected("Multi-View Rendering").rfind("off: not supported", 0) == 0;
    });
    // Not when the game's settings changed since that game start (the log's Game settings line has the ones it started with).
    c.BindFunc("game_taa_off", [detected](Rml::Variant& v) {
        const GameAa then = ParseGameAa(detected("Game settings"));
        const bool changed = then.found && g.gameAa.found && (then.msaa != g.gameAa.msaa || then.taa != g.gameAa.taa);
        v = detected("Game TAA").rfind("off", 0) == 0 && !changed;
    });
    // The game's VR graphics settings now: MSAA on or TAA off, which DLSS and FSR cannot work with.
    c.BindFunc("game_aa_wrong", [](Rml::Variant& v) { v = g.gameAa.found && !g.gameAa.Taa(); });
    c.BindFunc("game_aa_title", [](Rml::Variant& v) {
        static const char* const kMsaa[] = {"", " Low", " Medium", " High"};
        const int m = g.gameAa.msaa;
        v = Rml::String(m > 0 ? std::string("The game is set to MSAA") + (m <= 3 ? kMsaa[m] : "") + "."
                              : "TAA is off in the game.");
    });
    c.BindFunc("game_aa_msg", [](Rml::Variant& v) { v = Rml::String(g.gameAaMsg); });
    c.BindFunc("game_aa_msg_ok", [](Rml::Variant& v) { v = g.gameAaOk; });
    c.BindEventCallback("game_aa_fix", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        if (g.game || !g.gameAa.found || g.gameAa.Taa()) return;
        const std::string error = SetGameTaa(g.gameFile, g.home / L"backup");
        g.gameAaOk = error.empty();
        g.gameAaMsg = g.gameAaOk ? "The game is set to TAA with MSAA off, from its next start. Its old settings file is in "
                                   "x64\\qvfr\\backup."
                                 : "Could not change the game's settings: " + error + ".";
        LoadGameAa(true);
    });
    c.BindEventCallback("game_aa_dismiss", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        g.gameAaMsg.clear();
        Dirty();
    });
    // The proxy's DLSS5 line: the driver's NGX core was too old for the model.
    c.BindFunc("nr_driver_old", [detected](Rml::Variant& v) {
        v = detected("DLSS5").find("newer NVIDIA driver") != std::string::npos;
    });

    c.BindFunc("preset", [](Rml::Variant& v) { v = g.s.preset; });
    c.BindFunc("preset_name", [](Rml::Variant& v) { v = Rml::String(g.s.presetText); });
    c.BindFunc("custom", [](Rml::Variant& v) { v = g.s.Custom(); });
    c.BindEventCallback("set_preset", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty()) return;
        const int i = args[0].Get<int>();
        if (i < 0 || i >= (int)std::size(presets::kPresets)) return;
        WritePreset(g.ini, i);
        Changed();
    });
    c.BindEventCallback("back_to_preset", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        ClearPresetOverrides(g.ini);
        Changed();
    });

    // --- Shared: page, game, restart note, save error.
    c.Bind("page", &g.page);
    c.BindFunc("game", [](Rml::Variant& v) { v = g.game; });
    c.BindFunc("restart", [](Rml::Variant& v) { v = Rml::String(g.restart); });
    c.BindFunc("save_error", [](Rml::Variant& v) { v = Rml::String(g.saveError.empty() ? g.storeError : g.saveError); });
    c.BindEventCallback("open_url", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty()) return;
        const Rml::String which = args[0].Get<Rml::String>();
        const wchar_t* url = which == "github"    ? L"https://github.com/hypeapps/ams2-qvfr"
                             : which == "youtube" ? L"https://www.youtube.com/@hypevrtv"
                             // NVIDIA's DLSS5 model (not part of the mod), for the DLSS5 warning.
                             : which == "dlssnr" ? L"https://github.com/RankFTW/rhi-repo/releases/tag/dlssnr-310.9.16"
                                                 : nullptr;
        if (url) ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
    });

    // --- Profiles.
    c.Bind("profile_name", &g.profileName);
    c.BindFunc("profile", [](Rml::Variant& v) { v = Rml::String(g.profile); });
    c.BindFunc("profile_next", [](Rml::Variant& v) { v = Rml::String(NextProfile()); });
    c.BindFunc("profile_mode", [](Rml::Variant& v) {
        v = Rml::String(g.profileMode == ProfileMode::New      ? "new"
                        : g.profileMode == ProfileMode::Rename ? "rename"
                        : g.profileMode == ProfileMode::Delete ? "delete"
                        : g.askReset                           ? "reset"
                                                               : "actions");
    });
    c.BindFunc("name_error", [](Rml::Variant& v) { v = Rml::String(g.nameError); });
    c.BindFunc("profile_error", [](Rml::Variant& v) { v = Rml::String(g.profileError.empty() ? g.storeError : g.profileError); });
    c.BindEventCallback("profile_new", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        size_t n = g.profiles.size() + 1;
        while (HaveProfile("Profile " + std::to_string(n))) ++n;
        g.profileName = "Profile " + std::to_string(n);
        SetProfileMode(ProfileMode::New);
    });
    c.BindEventCallback("profile_rename", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        g.profileName = g.profile;
        SetProfileMode(ProfileMode::Rename);
    });
    c.BindEventCallback("profile_delete", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        RefreshProfiles();
        if (!NextProfile().empty()) SetProfileMode(ProfileMode::Delete);
    });
    c.BindEventCallback("profile_cancel", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        SetProfileMode(ProfileMode::Actions);
    });
    c.BindEventCallback("profile_apply", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        if (g.profileMode == ProfileMode::Delete) DeleteActive();
        else ApplyProfileName();
    });
    // The field: Enter (a change event with "linebreak") applies the name, Escape cancels.
    c.BindEventCallback("profile_enter", [](Rml::DataModelHandle, Rml::Event& e, const Rml::VariantList&) {
        if (!e.GetParameter<bool>("linebreak", false)) return;
        if (auto* f = rmlui_dynamic_cast<Rml::ElementFormControl*>(e.GetCurrentElement())) g.profileName = f->GetValue();
        ApplyProfileName();
    });
    c.BindEventCallback("profile_key", [](Rml::DataModelHandle, Rml::Event& e, const Rml::VariantList&) {
        if (e.GetParameter<int>("key_identifier", 0) == Rml::Input::KI_ESCAPE) SetProfileMode(ProfileMode::Actions);
    });

    // --- Reset to the defaults (asked first): the default qvfr.ini, keeping the VR API (part of the install, not a
    // preference) and which profile it is.
    c.BindFunc("ask_reset", [](Rml::Variant& v) { v = g.askReset; });
    c.BindEventCallback("reset_defaults", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        SetProfileMode(ProfileMode::Actions);
        g.askReset = true;
    });
    c.BindEventCallback("cancel_reset", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        g.askReset = false;
        Dirty();
    });
    c.BindEventCallback("confirm_reset", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        if (!g.askReset) return;
        const std::string path = g.ini.GetOr("runtime", "path", "openxr");
        const bool check = CheckOn(), pre = PreReleasesOn(), profiles = ProfilesOn();
        const std::string skip = g.ini.GetOr("update", "skip", "");
        g.ini.LoadText(DefaultIniText());
        g.ini.Set("runtime", "path", path);
        // The update check's choices and a skipped version are no settings of the mod.
        if (!check) g.ini.Set("update", "check", "0");
        if (pre) g.ini.Set("update", "prereleases", "1");
        if (!skip.empty()) g.ini.Set("update", "skip", skip);
        if (profiles) g.ini.Set("profile", "name", g.profile);
        Changed();
        HoldProfileList();
    });

    // --- Updates (update.h): the banner on every page and the Updates card on the Files page.
    c.BindFunc("version", [](Rml::Variant& v) { v = Rml::String(CurrentVersion()); });
    c.BindFunc("upd_build", [](Rml::Variant& v) { v = UpdatesAvailableInThisBuild(); });
    c.BindFunc("upd", [](Rml::Variant& v) { v = Rml::String(g.upd); });
    c.BindFunc("upd_check", [](Rml::Variant& v) { v = CheckOn(); }, [](const Rml::Variant& v) {
        const bool on = v.Get<bool>();
        if (on == CheckOn()) return;
        Set("update", "check", on ? "1" : "0");
        if (on && g.upd == "idle") StartCheck();
    });
    // The release found may be a pre-release that is no longer wanted, or a pre-release may now be newer: checked again,
    // unless the person has neither the check on nor checked yet.
    c.BindFunc("upd_prereleases", [](Rml::Variant& v) { v = PreReleasesOn(); }, [](const Rml::Variant& v) {
        const bool on = v.Get<bool>();
        if (on == PreReleasesOn()) return;
        Set("update", "prereleases", on ? "1" : "0");
        if (CheckOn() || g.upd != "idle") StartCheck();
    });
    c.BindFunc("upd_version", [](Rml::Variant& v) { v = Rml::String(g.release.version); });
    c.BindFunc("upd_error", [](Rml::Variant& v) { v = Rml::String(g.updError); });
    c.BindFunc("upd_busy", [](Rml::Variant& v) { v = g.job != nullptr; });
    c.BindFunc("upd_have", [](Rml::Variant& v) { v = HaveRelease(); });
    c.BindFunc("upd_notes", [](Rml::Variant& v) { v = TrustedPage(g.release.page); });
    c.BindFunc("upd_can_install", [](Rml::Variant& v) { v = CanInstall(); });
    // Why Install is off for a release found.
    c.BindFunc("upd_block", [](Rml::Variant& v) {
        v = Rml::String(!HaveRelease() || g.job ? ""
                        : g.game               ? "Close the game to install."
                        : !g.files.gameFolder  ? "The settings are not in the game's x64\\qvfr folder, so they cannot install."
                                               : "");
    });
    c.BindFunc("upd_progress", [](Rml::Variant& v) {
        const unsigned long long got = g.job ? g.job->got.load() : 0;
        v = got < g.release.size ? Fmt("Downloading %.1f of %.0f MB", got / 1048576.0, g.release.size / 1048576.0)
                                 : Rml::String("Checking the download and putting the files in place");
    });
    c.BindFunc("upd_progress_pct", [](Rml::Variant& v) {
        const unsigned long long got = g.job ? g.job->got.load() : 0;
        v = Fmt("%.1f%%", g.release.size ? 100.0 * (double)(std::min)(got, g.release.size) / (double)g.release.size : 0.0);
    });
    c.BindFunc("upd_status", [](Rml::Variant& v) {
        const std::string& u = g.upd;
        v = Rml::String(!UpdatesAvailableInThisBuild() ? "This build does not look for updates (a diagnostic or development build)."
                        : u == "checking"              ? "Asking GitHub for the newest release..."
                        : u == "failed"                ? "Could not check: " + g.updError + "."
                        : u == "newest"                ? (PreReleasesOn() ? "You have the newest version."
                                                                          : "You have the newest release (pre-releases not included).")
                        : u == "installing"            ? "Installing version " + g.release.version + "..."
                        : HaveRelease()                ? "Version " + g.release.version + " is available" +
                                                  (u == "skipped" ? " (you skipped it)." : ".")
                                                       : "Not checked yet.");
    });
    c.BindFunc("upd_message", [](Rml::Variant& v) { v = Rml::String(g.updMessage); });
    c.BindEventCallback("upd_check_now", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) { StartCheck(); });
    c.BindEventCallback("upd_install", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) { StartInstall(); });
    c.BindEventCallback("upd_skip", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        if (g.upd != "available") return;
        Set("update", "skip", g.release.version);
        g.upd = "skipped";
        Dirty();
    });
    c.BindEventCallback("upd_dismiss", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        g.updMessage.clear();
        if (g.upd == "install_failed") g.upd = "available";
        Dirty();
    });
    c.BindEventCallback("upd_open_notes", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        if (TrustedPage(g.release.page))
            ShellExecuteW(nullptr, L"open", fs::u8path(g.release.page).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    });
    // Go back: the version the last update replaced (or, after going back, the one left).
    c.BindFunc("upd_backup", [](Rml::Variant& v) { v = g.haveBackup; });
    c.BindFunc("upd_backup_version", [](Rml::Variant& v) { v = Rml::String(g.backup.version); });
    c.BindFunc("upd_backup_newer", [](Rml::Variant& v) { v = g.haveBackup && CompareVersions(g.backup.version, CurrentVersion()) > 0; });
    c.BindFunc("upd_can_back", [](Rml::Variant& v) { v = g.haveBackup && !g.job && !g.game; });
    c.BindFunc("upd_ask_back", [](Rml::Variant& v) { v = g.askBack; });
    c.BindFunc("upd_back_error", [](Rml::Variant& v) { v = Rml::String(g.backError); });
    c.BindEventCallback("upd_back_ask", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        g.askBack = g.haveBackup && !g.job && !g.game;
        Dirty();
    });
    c.BindEventCallback("upd_back", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (g.askBack && !args.empty() && args[0].Get<bool>()) StartRestore();
        g.askBack = false;
        Dirty();
    });

    // --- Resolution.
    c.BindFunc("grid_known", [](Rml::Variant& v) { v = g.log.gridW != 0; });
    c.BindFunc("from_log", [](Rml::Variant& v) {
        v = g.log.gridW && (unsigned)g.manualW == g.log.gridW && (unsigned)g.manualH == g.log.gridH;
    });
    c.BindFunc("log_grid_text", [](Rml::Variant& v) { v = Fmt("%u x %u", g.log.gridW, g.log.gridH); });
    c.BindEventCallback("use_log_res", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        if (g.log.gridW) {
            g.manualW = (int)g.log.gridW;
            g.manualH = (int)g.log.gridH;
        }
        Dirty();
    });
    c.BindFunc("log_when", [](Rml::Variant& v) { v = Rml::String(g.log.when); });
    // The fields show these values one way and apply what was typed on Enter or when they lose the focus (applying on
    // every key would redraw the field while typing). Not a number in 16..16384: the field gets the old value back.
    c.BindFunc("manual_w", [](Rml::Variant& v) { v = g.manualW; });
    c.BindFunc("manual_h", [](Rml::Variant& v) { v = g.manualH; });
    auto apply = [](Rml::Event& e, const Rml::VariantList& args, bool onlyEnter) {
        if (onlyEnter && !e.GetParameter<bool>("linebreak", false)) return;
        auto* field = rmlui_dynamic_cast<Rml::ElementFormControl*>(e.GetCurrentElement());
        if (!field || args.empty()) return;
        int* target = args[0].Get<Rml::String>() == "h" ? &g.manualH : &g.manualW;
        const int n = std::atoi(field->GetValue().c_str());
        if (n >= 16 && n <= 16384) *target = n;
        field->SetValue(std::to_string(*target));
        Dirty();
    };
    c.BindEventCallback("res_apply", [apply](Rml::DataModelHandle, Rml::Event& e, const Rml::VariantList& a) { apply(e, a, false); });
    c.BindEventCallback("res_enter", [apply](Rml::DataModelHandle, Rml::Event& e, const Rml::VariantList& a) { apply(e, a, true); });
    c.BindFunc("pv_dfr", [](Rml::Variant& v) { v = g.previewDfr; });
    c.BindEventCallback("pv", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (!args.empty()) g.previewDfr = args[0].Get<bool>();
        Dirty();
    });
    c.BindFunc("canvas_h", [](Rml::Variant& v) { const Res r = Compute(); v = Fmt("%.0fdp", 400.0 * r.gh / r.gw); });
    // The pixel bar: outer and focus as rendered, over a full render at the render resolution (the focus part capped at
    // the bar).
    c.BindFunc("outer_mpx", [](Rml::Variant& v) { const Res r = Compute(); v = Fmt("%.1f", (double)r.row * r.roh / 1e6); });
    c.BindFunc("focus_mpx", [](Rml::Variant& v) { const Res r = Compute(); v = Fmt("%.1f", (double)r.rfw * r.rfh / 1e6); });
    c.BindFunc("bar_outer", [](Rml::Variant& v) {
        const Res r = Compute();
        v = Fmt("%.2f%%", (std::min)(100.0, 100.0 * r.row * r.roh / r.full));
    });
    c.BindFunc("bar_focus", [](Rml::Variant& v) {
        const Res r = Compute();
        const double o = (std::min)(100.0, 100.0 * r.row * r.roh / r.full);
        v = Fmt("%.2f%%", (std::min)(100.0 - o, 100.0 * r.rfw * r.rfh / r.full));
    });
    c.BindFunc("fewer", [](Rml::Variant& v) { const Res r = Compute(); v = Fmt("%.1f", r.total > 0 ? r.full / r.total : 0.0); });
    c.BindFunc("saves", [](Rml::Variant& v) { const Res r = Compute(); v = r.total < r.full; });
    c.BindFunc("focus_pct", [](Rml::Variant& v) { v = Fmt("%.0f%%", g.s.focusMultiplier * 100); });
    c.BindFunc("focus_area", [](Rml::Variant& v) { const Res r = Compute(); v = Fmt("%.0f x %.0f%%", r.sx * 100, r.sy * 100); });
    // The fully sharp centre: the focus area less the blend on each side (none at a transition of 50%).
    c.BindFunc("sharp_area", [](Rml::Variant& v) {
        const Res r = Compute();
        v = Fmt("%.0f x %.0f%%", r.sx * (1 - 2 * r.m) * 100, r.sy * (1 - 2 * r.m) * 100);
    });
    c.BindFunc("sharp_none", [](Rml::Variant& v) { v = g.s.smoothen >= 0.495f; });
    c.BindFunc("shifted", [](Rml::Variant& v) { const Res r = Compute(); v = std::fabs(r.offX) > 0.004f || std::fabs(r.offY) > 0.004f; });
    c.BindFunc("focus_left", [](Rml::Variant& v) { const Res r = Compute(); v = Fmt("%.2f%%", 100 * Inside(0.5f - r.offX / 2 - r.sx / 2, r.sx, CropLeft(), g.s.KeptWidth())); });
    c.BindFunc("focus_top", [](Rml::Variant& v) { const Res r = Compute(); v = Fmt("%.2f%%", 100 * Inside(0.5f - r.offY / 2 - r.sy / 2, r.sy, CropTop(), g.s.KeptHeight())); });
    c.BindFunc("crop_l", [](Rml::Variant& v) { v = Fmt("%.2f%%", 100 * CropLeft()); });
    c.BindFunc("crop_r", [](Rml::Variant& v) { v = Fmt("%.2f%%", 100 * (1 - g.s.KeptWidth() - CropLeft())); });
    c.BindFunc("crop_t", [](Rml::Variant& v) { v = Fmt("%.2f%%", 100 * CropTop()); });
    c.BindFunc("crop_b", [](Rml::Variant& v) { v = Fmt("%.2f%%", 100 * (1 - g.s.KeptHeight() - CropTop())); });
    c.BindFunc("crop_kept", [](Rml::Variant& v) { v = Fmt("%.0f", 100 * g.s.KeptWidth() * g.s.KeptHeight()); });
    c.BindFunc("focus_w", [](Rml::Variant& v) { v = Fmt("%.2f%%", 100 * Compute().sx); });
    c.BindFunc("focus_h", [](Rml::Variant& v) { v = Fmt("%.2f%%", 100 * Compute().sy); });
    c.BindFunc("sharp_inset", [](Rml::Variant& v) { v = Fmt("%.2f%%", 100 * g.s.smoothen); });
    c.BindFunc("sharp_size", [](Rml::Variant& v) { v = Fmt("%.2f%%", 100 * (std::max)(0.0f, 1 - 2 * g.s.smoothen)); });
    c.BindFunc("outer_lines", [](Rml::Variant& v) { v = Lines((std::max)(2.5f, 6 / g.s.peripheral), "#ffffff1f"); });
    c.BindFunc("focus_lines", [](Rml::Variant& v) { v = Lines((std::max)(2.0f, 6 / g.s.focusMultiplier), "#ffb3a847"); });
    c.BindFunc("mpx", [](Rml::Variant& v) { v = Fmt("%.1f", Compute().total / 1e6); });
    c.BindFunc("share", [](Rml::Variant& v) { const Res r = Compute(); v = Fmt("%.0f", 100 * r.total / r.full); });
    c.BindFunc("full_mpx", [](Rml::Variant& v) { v = Fmt("%.1f", Compute().full / 1e6); });
    c.BindFunc("outer_size", [](Rml::Variant& v) { const Res r = Compute(); v = SizeText(r.row, r.roh, r.ow, r.oh, "", "to"); });
    c.BindFunc("outer_density", [](Rml::Variant& v) { v = Fmt("%.0f%%", g.s.peripheral * 100); });
    c.BindFunc("focus_size", [](Rml::Variant& v) { const Res r = Compute(); v = SizeText(r.rfw, r.rfh, r.fw, r.fh, "", "to"); });

    // --- Status.
    c.BindFunc("log_found", [](Rml::Variant& v) { v = g.log.found; });
    c.BindFunc("detected_written", [](Rml::Variant& v) { v = g.log.detectedWritten; });
    c.BindFunc("no_gaze", [](Rml::Variant& v) { v = g.noGaze; });
    c.Bind("findings", &g.findings);
    c.Bind("detected", &g.detected);
    c.BindEventCallback("open_log", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        ShellExecuteW(nullptr, L"open", g.log.file.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    });
    c.BindEventCallback("open_logs", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        ShellExecuteW(nullptr, L"explore", g.logDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    });

    // --- Log.
    c.Bind("log_lines", &g.logLines);
    c.BindFunc("log_cut", [](Rml::Variant& v) { v = g.logTotal > g.logLines.size(); });
    c.BindFunc("log_total", [](Rml::Variant& v) { v = (int)g.logTotal; });
    c.BindFunc("log_shown", [](Rml::Variant& v) { v = (int)g.logLines.size(); });
    c.BindFunc("log_name", [](Rml::Variant& v) { v = g.log.file.filename().string(); });

    // --- Files. Repair and the Valve DLL ask first (an inline confirmation instead of a dialog).
    c.Bind("file_rows", &g.fileRows);
    c.BindFunc("files_msg", [](Rml::Variant& v) { v = Rml::String(g.filesMsg); });
    c.BindFunc("confirm", [](Rml::Variant& v) { v = Rml::String(g.confirm); });
    c.BindFunc("can_repair", [](Rml::Variant& v) {
        v = !g.game && g.files.gameFolder && g.files.spare && g.files.gameDll != GameDll::Proxy;
    });
    c.BindFunc("can_valve", [](Rml::Variant& v) { v = !g.game && g.files.gameFolder && g.files.gameDll != GameDll::Valve; });
    c.BindEventCallback("check_files", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        g.filesMsg.clear();
        CheckNow();
    });
    c.BindEventCallback("ask", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty() || g.game) return;
        const Rml::String what = args[0].Get<Rml::String>();
        const bool ok = what == "repair" ? g.files.gameFolder && g.files.spare && g.files.gameDll != GameDll::Proxy
                                         : g.files.gameFolder && g.files.gameDll != GameDll::Valve;
        if (ok) g.confirm = what;
        Dirty();
    });
    c.BindEventCallback("answer", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (!args.empty() && args[0].Get<bool>()) g.filesMsg = g.confirm == "repair" ? RepairProxy(g.home) : RestoreValve(g.home);
        g.confirm.clear();
        CheckNow();
    });
    g.model = c.GetModelHandle();
}

// The embedded fonts (qvfr_config.rc): Inter for text (made for reading on screens), Barlow Condensed for the page
// title, the menu, buttons and values, Tabler Icons for icons. Each weight is registered under one family name so the
// page picks it by font-weight.
void LoadFonts() {
    struct Face {
        const wchar_t* resource;
        const char* family;
        int weight;
    } faces[] = {{L"FONT_BODY_400", "Inter", 400},            {L"FONT_BODY_500", "Inter", 500},
                 {L"FONT_BODY_600", "Inter", 600},            {L"FONT_HEAD_600", "Barlow Condensed", 600},
                 {L"FONT_HEAD_700", "Barlow Condensed", 700}, {L"FONT_HEAD_800", "Barlow Condensed", 800},
                 {L"FONT_ICONS", "Tabler Icons", 400}};
    for (const Face& f : faces) {
        HRSRC r = FindResourceW(nullptr, f.resource, MAKEINTRESOURCEW(10));  // RT_RCDATA; resources stay mapped
        HGLOBAL h = r ? LoadResource(nullptr, r) : nullptr;
        if (!h) continue;
        Rml::LoadFontFace({(const Rml::byte*)LockResource(h), (size_t)SizeofResource(nullptr, r)}, f.family,
                          Rml::Style::FontStyle::Normal, (Rml::Style::FontWeight)f.weight);
    }
    // The log in Consolas from Windows (not shipped: its license does not allow that); without it the page falls back
    // to Inter.
    wchar_t win[MAX_PATH];
    GetWindowsDirectoryW(win, MAX_PATH);
    static std::string consolas = ReadFile(fs::path(win) / L"Fonts" / L"consola.ttf");
    if (!consolas.empty())
        Rml::LoadFontFace({(const Rml::byte*)consolas.data(), consolas.size()}, "Log Mono", Rml::Style::FontStyle::Normal,
                          Rml::Style::FontWeight::Normal);
}

void StyleWindow() {
    HWND hwnd = FindWindowW(L"AMS2 QVFR", nullptr);
    if (!hwnd) return;
    g.hwnd = hwnd;
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)LoadIconW(inst, MAKEINTRESOURCEW(1)));
    SendMessageW(hwnd, WM_SETICON, ICON_SMALL,
                 (LPARAM)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    const COLORREF caption = RGB(0x0c, 0x0a, 0x0a);
    DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR */, &caption, sizeof(caption));
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    SetTimer(hwnd, 1, 1000, nullptr);  // wakes the power-save loop for the game, ini and log polling
}

// QVFR_GUI_TRACE=<file>: logs mousedown, click and change events with their targets.
struct Trace : Rml::EventListener {
    FILE* f = nullptr;
    void ProcessEvent(Rml::Event& e) override {
        Rml::Element* t = e.GetTargetElement();
        const Rml::Vector2f m = e.GetUnprojectedMouseScreenPos();
        fprintf(f, "%s at %.0f,%.0f on <%s class='%s'>\n", e.GetType().c_str(), m.x, m.y, t ? t->GetTagName().c_str() : "?",
                t ? t->GetClassNames().c_str() : "");
        fflush(f);
    }
};

// A version given on the command line: its plain characters only (it is shown in the window).
std::string VersionArg(const wchar_t* arg) {
    std::string v;
    for (; *arg && v.size() < 40; ++arg)
        if ((*arg < 128 && iswalnum(*arg)) || *arg == L'.' || *arg == L'-') v += (char)*arg;
    return v;
}

fs::path ExeDir() {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return fs::path(buf).parent_path();
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    g.home = ExeDir();
    Files files;
    for (int i = 1; i < argc; ++i) {
        if (!wcscmp(argv[i], L"--home") && i + 1 < argc) g.home = argv[++i];
        else if (!wcscmp(argv[i], L"--tab") && i + 1 < argc) g.page = std::clamp(_wtoi(argv[++i]), 0, kPages - 1);
        else if (!wcscmp(argv[i], L"--ui") && i + 1 < argc) files.uiDir = argv[++i];
        else if (!wcscmp(argv[i], L"--game-settings") && i + 1 < argc) g.gameFile = argv[++i];
        else if (!wcscmp(argv[i], L"--updated") && i + 1 < argc) {
            const std::string old = VersionArg(argv[++i]);
            g.updMessage = std::string("Version ") + CurrentVersion() + " is installed (you had " + old +
                           "). Your settings stayed. If it does not suit you, Go back below puts " + old + " back.";
        } else if (!wcscmp(argv[i], L"--went-back") && i + 1 < argc) {
            const std::string left = VersionArg(argv[++i]);
            g.updMessage = std::string("Version ") + CurrentVersion() + " is back. Your settings stayed.";
            if (CompareVersions(left, CurrentVersion()) > 0)
                g.updMessage += " The update check skips " + left + " and offers the next newer release.";
        }
        else if (!wcscmp(argv[i], L"--selftest") && i + 1 < argc) {
            // Redirected output (a pipe) is already stdout; a console window needs attaching.
            const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
            if ((!out || GetFileType(out) == FILE_TYPE_UNKNOWN) && AttachConsole(ATTACH_PARENT_PROCESS)) {
                FILE* f = nullptr;
                freopen_s(&f, "CONOUT$", "w", stdout);
            }
            return RunSelfTest(argv[i + 1]);
        }
    }
    g.iniPath = g.home / L"qvfr.ini";
    g.logDir = g.home / L"logs";
    g.profileDir = g.home / L"profiles";
    std::error_code ec;
    if (!fs::exists(g.iniPath, ec)) {
        IniFile d;
        d.LoadText(DefaultIniText());
        d.Save(g.iniPath);
    }
    Reload();
    g.previewDfr = g.lastFollow = g.s.followGaze;
    if (g.gameFile.empty()) g.gameFile = GameGraphicsFile();
    LoadGameAa(true);
    LoadLog();
    CheckNow();
    RefreshProfiles();

    (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);  // PngToTga
    if (!Backend::Initialize(kTitle, 1160, 840, true)) {
        MessageBoxA(nullptr, "Direct3D 11 is not available.", kTitle, MB_ICONERROR);
        return 1;
    }
    StyleWindow();
    Rml::SetSystemInterface(Backend::GetSystemInterface());
    Rml::SetRenderInterface(Backend::GetRenderInterface());
    Rml::SetFileInterface(&files);
    Rml::Initialise();
    LoadFonts();
    Rml::Context* ctx = Rml::CreateContext("main", Rml::Vector2i(1160, 840));
    BindModel(ctx);
    Rml::ElementDocument* doc = ctx->LoadDocument("main.rml");
    if (!doc) {
        MessageBoxA(nullptr, "The window layout (main.rml) could not be loaded.", kTitle, MB_ICONERROR);
        return 1;
    }
    doc->Show();
    Trace trace;
    wchar_t tracePath[MAX_PATH];
    if (GetEnvironmentVariableW(L"QVFR_GUI_TRACE", tracePath, MAX_PATH) && (trace.f = _wfopen(tracePath, L"w")) != nullptr) {
        doc->AddEventListener(Rml::EventId::Mousedown, &trace, true);
        doc->AddEventListener(Rml::EventId::Click, &trace, true);
        doc->AddEventListener(Rml::EventId::Change, &trace, true);
    }

    // Updates: what an earlier install left cleared (but the backup for Go back), then the check if the player wants it.
    if (UpdatesAvailableInThisBuild()) {
        CleanUpdateFolder(g.home);
        RefreshBackup();
        if (CheckOn()) StartCheck();
    }

    // The pages share one scrolling #main; each keeps its own position.
    Rml::Element* main = doc->GetElementById("main");
    float pageScroll[kPages] = {};
    int shownPage = g.page;
    for (bool running = true, onLog = false; running;) {
        running = Backend::ProcessEvents(ctx, nullptr, true);
        Poll();
        if (!g.restartArgs.empty()) running = false;
        if (g.page == 4 && !onLog) g.scrollLog = true;  // opening the Log page shows the end
        onLog = g.page == 4;
        const bool switched = g.page != shownPage && main;
        if (switched) pageScroll[shownPage] = main->GetScrollTop();  // still the old page's layout
        if (switched && g.page == 0) RefreshProfiles();
        SyncProfileList(doc);
        Rml::Element* held = main && !switched && g.page == 0 && Now() < g.holdListUntil ? doc->GetElementById("profile_list") : nullptr;
        const float heldTop = held ? held->GetAbsoluteTop() : 0, heldScroll = held ? main->GetScrollTop() : 0;
        ctx->Update();
        if (switched) main->SetScrollTop(pageScroll[g.page]);
        // Only when the rows above it changed: the player may be scrolling.
        if (held && std::fabs(held->GetAbsoluteTop() + main->GetScrollTop() - heldTop - heldScroll) > 0.5f)
            main->SetScrollTop(main->GetScrollTop() + held->GetAbsoluteTop() - heldTop);
        shownPage = g.page;
        if (g.focusProfileName) {  // the field that just appeared takes the keys, its text selected
            if (auto* f = rmlui_dynamic_cast<Rml::ElementFormControlInput*>(doc->GetElementById("profile_name"))) {
                f->Focus();
                f->Select();
            }
            g.focusProfileName = false;
        }
        if (g.scrollLog && g.page == 4) {  // after the layout of the new lines: show the end of the log
            if (Rml::Element* box = doc->GetElementById("logbox")) box->SetScrollTop(box->GetScrollHeight());
            g.scrollLog = false;
        }
        Backend::BeginFrame();
        ctx->Render();
        Backend::PresentFrame();
    }
    // An install or going back that is still moving files finishes first: stopping it halfway would leave the mod's
    // files mixed.
    while (g.job && g.job->kind != UpdateJob::Kind::Check && !g.job->done) Sleep(50);
    if (g.dirty) g.ini.Save(g.iniPath);
    if (g.storeProfile) StoreActive();
    if (trace.f) fclose(trace.f);
    Rml::Shutdown();
    Backend::Shutdown();
    if (!g.restartArgs.empty()) StartReplacement();
    return 0;
}
