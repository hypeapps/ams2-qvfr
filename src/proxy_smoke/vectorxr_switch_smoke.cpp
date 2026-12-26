// --vectorxr-switch: VectorXR's own on and off switch (vectorxr_switch.h) from small settings files:
// - on and off, and what counts as on: no file, broken JSON, no "core", a switch that is not a bool, another version;
// - an application's own "enabled" does not count;
// - live: a change of the file is seen, a file that cannot be read keeps the last known state;
// - where the file is: VECTORXR_CONFIG_PATH, else %LOCALAPPDATA%.
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "vectorxr_switch.h"

namespace {

namespace fs = std::filesystem;
using namespace qvfr::vectorxr;

int g_bad = 0;

void Check(bool ok, const char* what) {
    printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_bad;
}

// Every write gets a later write time than the one before, however fast they follow.
void Write(const fs::path& file, const std::string& text) {
    static fs::file_time_type time = fs::file_time_type::clock::now();
    std::ofstream(file, std::ios::binary) << text;
    time += std::chrono::seconds(1);
    fs::last_write_time(file, time);
}

std::string Settings(const char* core, const char* applications = "[]", const char* version = "3") {
    return std::string("{\n  \"version\": ") + version + ",\n  \"core\": {\n    \"osd\": { \"enabled\": true },\n    " + core +
           "\n  },\n  \"applications\": " + applications + ",\n  \"modules\": { \"turbo\": { \"enabled\": true } }\n}\n";
}

}  // namespace

int RunVectorXrSwitch(const fs::path& home) {
    printf("VectorXR's own switch\n");
    const fs::path dir = home / L"vectorxr";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / L"VectorXR" / L"config", ec);
    const fs::path file = dir / L"VectorXR" / L"config" / L"settings.json";
    const std::string on = Settings("\"enabled\": true"), off = Settings("\"enabled\": false");
    auto read = [&](const std::string& text) {
        Write(file, text);
        return ReadSwitch(file);
    };

    Check(ReadSwitch(file) == Switch::Unknown && ReadSwitch({}) == Switch::Unknown, "no file: unknown");
    Check(read(on) == Switch::On, "core.enabled true: on");
    Check(read(off) == Switch::Off, "core.enabled false: off");
    Check(read(Settings("\"enabled\": true", R"([{"id": "ams2avx", "enabled": false, "match": {"exe": "AMS2AVX.exe"}}])")) ==
              Switch::On,
          "the game's own entry with enabled false: still on");
    Check(read("") == Switch::Unknown && read(off.substr(0, off.size() / 2)) == Switch::Unknown &&
              read(off + "}") == Switch::Unknown,
          "an empty, cut or broken file: unknown");
    Check(read(R"({"version": 3, "applications": [], "modules": {}})") == Switch::Unknown &&
              read(R"({"version": 3, "core": false})") == Switch::Unknown && read("[]") == Switch::Unknown,
          "no core: unknown");
    Check(read(Settings("\"logLevel\": \"info\"")) == Switch::Unknown && read(Settings("\"enabled\": 0")) == Switch::Unknown &&
              read(Settings("\"enabled\": \"false\"")) == Switch::Unknown,
          "no core.enabled, or not a bool: unknown");
    Check(read(Settings("\"enabled\": false", "[]", "4")) == Switch::Unknown &&
              read(R"({"core": {"enabled": false}})") == Switch::Unknown,
          "another version of the format, or none: unknown");

    LiveSwitch live;
    fs::remove(file, ec);
    Check(live.On(file), "live: on without a file");
    Write(file, off);
    Check(!live.On(file) && !live.On(file), "... off once the file says so");
    Write(file, off.substr(0, off.size() / 2));
    const bool cut = live.On(file);
    fs::remove(file, ec);
    Check(!cut && !live.On(file), "... still off while the file is cut or missing");
    Write(file, on);
    Check(live.On(file), "... on again");
    const auto time = fs::last_write_time(file);
    std::ofstream(file, std::ios::binary) << off;
    fs::last_write_time(file, time);
    const bool unread = live.On(file);
    Write(file, off);
    Check(unread && !live.On(file), "... read again only when the write time changed");

    SetEnvironmentVariableW(L"VECTORXR_CONFIG_PATH", nullptr);
    SetEnvironmentVariableW(L"LOCALAPPDATA", dir.c_str());
    const bool local = SettingsFile() == file;
    SetEnvironmentVariableW(L"VECTORXR_CONFIG_PATH", (dir / L"own.json").c_str());
    const bool own = SettingsFile() == dir / L"own.json";
    SetEnvironmentVariableW(L"VECTORXR_CONFIG_PATH", nullptr);
    SetEnvironmentVariableW(L"LOCALAPPDATA", nullptr);
    Check(local && own && SettingsFile().empty(), "the file: VECTORXR_CONFIG_PATH, else in %LOCALAPPDATA%");

    printf("%s (%d failures)\n", g_bad ? "VectorXR switch test FAILED" : "VectorXR switch test OK", g_bad);
    return g_bad ? 1 : 0;
}
