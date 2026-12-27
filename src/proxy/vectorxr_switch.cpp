#include "vectorxr_switch.h"

#include <windows.h>

#include <string>

#include "ini_file.h"
#include "json.h"

namespace qvfr::vectorxr {

namespace {

constexpr const char* kVersion = "3";         // the format of VectorXR's settings
constexpr LONGLONG kMaxBytes = 4 * 1024 * 1024;

std::filesystem::path EnvPath(const wchar_t* name) {
    const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);  // with the terminator
    if (size <= 1) return {};
    std::wstring value(size, L'\0');
    value.resize(GetEnvironmentVariableW(name, value.data(), size));
    return value;
}

bool ReadText(const std::filesystem::path& path, std::string& text) {
    // FILE_SHARE_DELETE: VectorXR's app can replace the file while it is open here.
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart <= kMaxBytes;
    if (ok) {
        text.resize((size_t)size.QuadPart);
        DWORD got = 0;
        ok = ReadFile(f, text.data(), (DWORD)text.size(), &got, nullptr) && got == text.size();
    }
    CloseHandle(f);
    return ok;
}

}  // namespace

std::filesystem::path SettingsFile() {
    if (const std::filesystem::path set = EnvPath(L"VECTORXR_CONFIG_PATH"); !set.empty()) return set;
    const std::filesystem::path local = EnvPath(L"LOCALAPPDATA");
    return local.empty() ? local : local / L"VectorXR" / L"config" / L"settings.json";
}

Switch ReadSwitch(const std::filesystem::path& settings) {
    using config::json::Value;
    std::string text;
    Value root;
    if (!ReadText(settings, text) || !config::json::Parse(text, root)) return Switch::Unknown;
    const Value* version = root.Find("version");
    if (!version || version->type != Value::Type::Number || version->text != kVersion) return Switch::Unknown;
    const Value* core = root.Find("core");
    const Value* enabled = core ? core->Find("enabled") : nullptr;
    if (!enabled || enabled->type != Value::Type::Bool) return Switch::Unknown;
    return enabled->boolean ? Switch::On : Switch::Off;
}

bool LiveSwitch::On(const std::filesystem::path& settings) {
    const unsigned long long time = config::FileTime(settings);
    if (!time || time != time_) {
        const Switch now = ReadSwitch(settings);
        if (now != Switch::Unknown) {
            last_ = now;
            time_ = time;
        }
    }
    return last_ != Switch::Off;
}

}  // namespace qvfr::vectorxr
