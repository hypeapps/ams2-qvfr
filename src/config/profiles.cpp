#include "profiles.h"

#include <algorithm>
#include <cwctype>

#include "settings.h"

namespace fs = std::filesystem;

namespace qvfr::config {

namespace {

constexpr size_t kMaxName = 40;  // characters

// UTF-8 to UTF-16; empty when it is not valid UTF-8.
std::wstring Wide(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)(std::max)(n, 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string Narrow(const std::wstring& w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)(std::max)(n, 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

// CON, NUL, COM1 and so on, also with an extension.
bool DeviceName(const std::wstring& name) {
    std::wstring base = name.substr(0, name.find(L'.'));
    while (!base.empty() && base.back() == L' ') base.pop_back();
    for (const wchar_t* d : {L"CON", L"PRN", L"AUX", L"NUL"})
        if (!_wcsicmp(base.c_str(), d)) return true;
    return base.size() == 4 && (!_wcsnicmp(base.c_str(), L"COM", 3) || !_wcsnicmp(base.c_str(), L"LPT", 3)) &&
           iswdigit(base[3]);
}

std::string Failed(const char* what, const std::string& name) {
    return std::string("Could not ") + what + " the profile " + name + " (error " + std::to_string(GetLastError()) + ")";
}

}  // namespace

std::string TrimName(const std::string& name) {
    const size_t a = name.find_first_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : name.substr(a, name.find_last_not_of(" \t\r\n") - a + 1);
}

std::string ProfileNameProblem(const std::string& name) {
    if (name.empty()) return "Type a name";
    const std::wstring w = Wide(name);
    if (w.empty()) return "This name has characters a file name cannot have";
    if (w.size() > kMaxName) return "The name is too long (at most " + std::to_string(kMaxName) + " characters)";
    for (wchar_t c : w)
        if (c < 32 || wcschr(L"<>:\"/\\|?*", c)) return "A name cannot have any of < > : \" / \\ | ? *";
    if (w.back() == L'.' || w.back() == L' ' || w.front() == L' ') return "A name cannot end with a dot";
    if (DeviceName(w)) return "Windows keeps this name for itself";
    return {};
}

bool SameProfile(const std::string& a, const std::string& b) {
    const std::wstring x = Wide(a), y = Wide(b);
    return CompareStringOrdinal(x.c_str(), (int)x.size(), y.c_str(), (int)y.size(), TRUE) == CSTR_EQUAL;
}

fs::path ProfileFile(const fs::path& dir, const std::string& name) { return dir / (Wide(name) + L".ini"); }

std::vector<std::string> ListProfiles(const fs::path& dir) {
    std::vector<std::wstring> names;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code type;
        if (!it->is_regular_file(type) || _wcsicmp(it->path().extension().c_str(), L".ini")) continue;
        const std::wstring name = it->path().stem().wstring();
        if (ProfileNameProblem(Narrow(name)).empty()) names.push_back(name);
    }
    std::sort(names.begin(), names.end(), [](const std::wstring& a, const std::wstring& b) {
        return CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE | SORT_DIGITSASNUMBERS, a.c_str(), -1,
                               b.c_str(), -1, nullptr, nullptr, 0) == CSTR_LESS_THAN;
    });
    std::vector<std::string> out;
    for (const std::wstring& n : names) out.push_back(Narrow(n));
    return out;
}

std::string FreeProfileName(const fs::path& dir) {
    std::string name = "Default";
    std::error_code ec;
    for (int i = 2; fs::exists(ProfileFile(dir, name), ec); ++i) name = "Default " + std::to_string(i);
    return name;
}

std::string ActiveProfile(const IniFile& ini) {
    const std::string name = ini.GetOr("profile", "name", "");
    return ProfileNameProblem(name).empty() ? name : std::string();
}

std::string StoreProfile(const fs::path& dir, const std::string& name, const IniFile& ini) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path file = ProfileFile(dir, name);
    IniFile doc = ini;
    doc.Set("profile", "name", name);
    IniFile old;
    if (old.Load(file) && old.Text() == doc.Text()) return {};
    return doc.Save(file) ? std::string() : Failed("save", name);
}

std::string UseProfile(const fs::path& dir, const std::string& name, IniFile& ini) {
    IniFile next, defaults;
    if (!next.Load(ProfileFile(dir, name)) || TrimName(next.Text()).empty()) return "Could not read the profile " + name;
    defaults.LoadText(DefaultIniText());
    const char* const own[][2] = {{"runtime", "path"},           {"runtime", "opencomposite"},
                                  {"runtime", "openxr_layer"},   {"runtime", "openxr_gaze_layers"},
                                  {"runtime", "vectorxr_alert"}, {"update", "check"},
                                  {"update", "prereleases"},     {"update", "skip"}};
    for (const auto& [section, key] : own) {
        std::string now, stored;
        const bool have = ini.Get(section, key, now);
        if (!have) now = defaults.GetOr(section, key, "");
        if (have || next.Get(section, key, stored)) next.Set(section, key, now);
    }
    next.Set("profile", "name", name);
    ini = next;
    return {};
}

std::string RenameProfile(const fs::path& dir, const std::string& from, const std::string& to) {
    std::error_code ec;
    if (!SameProfile(from, to) && fs::exists(ProfileFile(dir, to), ec)) return "There is already a profile " + to;
    return MoveFileExW(ProfileFile(dir, from).c_str(), ProfileFile(dir, to).c_str(), MOVEFILE_WRITE_THROUGH)
               ? std::string()
               : Failed("rename", from);
}

std::string DeleteProfile(const fs::path& dir, const std::string& name) {
    if (DeleteFileW(ProfileFile(dir, name).c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) return {};
    return Failed("delete", name);
}

std::string ProfileSummary(const IniFile& ini) {
    const Settings s = Read(ini);
    std::string t = s.quad ? "Quad views " + s.presetText + (s.Custom() ? " (changed)" : "") : "Quad views off";
    if (s.dlss) t += s.upscaler == "fsr" ? ", FSR" : ", DLSS";
    if (s.nr) t += ", DLSS5";
    if (s.framegen != "off") t += ", frame generation";
    return t;
}

}  // namespace qvfr::config
