#include "common.h"
#include "old_logs.h"


#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <thread>

namespace qvfr {

std::atomic<bool> g_diagDisabled{false};

namespace {

std::mutex g_logMutex;
FILE* g_log = nullptr;
bool g_logTried = false;
fs::path g_logFile;
Config g_cfg;
fs::path g_base;
fs::path g_runtimeDir;  // empty: x64\qvfr
fs::path g_fsrSpareDir;  // empty: none

const auto g_t0 = std::chrono::steady_clock::now();

void OpenLogLocked() {
    if (g_logTried) return;
    g_logTried = true;
    std::error_code ec;
    fs::create_directories(LogDir(), ec);
    RemoveOldLogs(LogDir());
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring name = L"qvfr_" + Widen(LocalTimeStamp()) + L"_" + fs::path(exe).stem().wstring() + L".log";
    g_logFile = LogDir() / name;
    g_log = _wfopen(g_logFile.c_str(), L"wb");
}

}  // namespace

double NowMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g_t0).count();
}

std::string LocalTimeStamp() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tm);
    return buf;
}

// Called from code paths outside Guarded, so it must never let an exception reach the game.
void LogRaw(const char* text) {
    try {
        std::lock_guard lock(g_logMutex);
        OpenLogLocked();
        if (g_log) {
            fputs(text, g_log);
            fputc('\n', g_log);
            fflush(g_log);
        }
    } catch (...) {
    }
}

namespace {

std::atomic<LogEcho> g_echo{nullptr};

void LogLine(const char* id, const char* text) {
    char line[4200];
    snprintf(line, sizeof(line), "[%10.1f] %s", NowMs(), text);
    LogRaw(line);
    const LogEcho echo = g_echo.load(std::memory_order_relaxed);
    if (echo && (strstr(text, "WARNING:") || strstr(text, "ERROR"))) {
        try {
            echo(id, text);
        } catch (...) {
        }
    }
}

}  // namespace

void SetLogEcho(LogEcho echo) { g_echo.store(echo, std::memory_order_relaxed); }

void Log(const char* fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    LogLine(nullptr, buf);
}

void LogFinding(const char* id, const char* line) { LogLine(id, line); }

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

fs::path ModuleDir() {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ModuleDir), &m);
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(m, buf, MAX_PATH);
    return n > 0 && n < MAX_PATH ? fs::path(buf).parent_path() : fs::path();
}

namespace {

bool g_baseFallback = false;

// A file can be created in `dir` (the game folder may sit where the user cannot write).
bool Writable(const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    HANDLE h = CreateFileW((dir / L".qvfr_write_test").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

}  // namespace

// Never logs: the log itself opens through it.
fs::path BaseDir() {
    if (g_base.empty()) {
        wchar_t env[MAX_PATH] = {};
        DWORD n = GetEnvironmentVariableW(L"QVFR_HOME", env, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            g_base = env;
        } else {
            g_base = ModuleDir() / L"qvfr";
            if (ModuleDir().empty() || !Writable(g_base)) {
                std::error_code ec;
                g_base = fs::temp_directory_path(ec) / L"ams2-qvfr";
                g_baseFallback = true;
            }
        }
    }
    return g_base;
}

void SetBaseDir(const fs::path& dir) {
    if (!dir.empty() && Writable(dir)) g_base = dir;
}

bool BaseDirIsFallback() {
    BaseDir();
    return g_baseFallback;
}

void SetRuntimeDir(const fs::path& dir) { g_runtimeDir = dir; }

fs::path RuntimeDir() { return g_runtimeDir.empty() ? ModuleDir() / L"qvfr" : g_runtimeDir; }

std::string RuntimeDirName() { return g_runtimeDir.empty() ? "x64\\qvfr" : Narrow(g_runtimeDir.wstring()); }

void SetFsrSpareDir(const fs::path& dir) { g_fsrSpareDir = dir; }

fs::path FsrSpareDir() { return g_fsrSpareDir; }

fs::path LogDir() { return BaseDir() / L"logs"; }

fs::path LogFile() {
    std::lock_guard lock(g_logMutex);
    OpenLogLocked();
    return g_logFile;
}

fs::path IniFile() { return BaseDir() / L"qvfr.ini"; }
fs::path BenchDir() { return BaseDir() / L"bench"; }

const Config& Cfg() { return g_cfg; }
Config& WritableCfg() { return g_cfg; }

bool RenderScalesLive(const Config& c) { return c.dlaa && (c.dlaaSr || c.quadMode == QuadMode::Quad); }

bool Upscales(float outer, float focus) { return std::min(outer, focus) < 0.995f; }

const char* ExpModeName(ExpMode m) {
    switch (m) {
        case ExpMode::Focus: return "focus";
        case ExpMode::Outer: return "outer";
        default: return "off";
    }
}

const char* QuadModeName(QuadMode m) {
    switch (m) {
        case QuadMode::Probe: return "probe";
        case QuadMode::Quad: return "quad";
        default: return "off";
    }
}

void ReportGuardFault(const char* where, unsigned long code) {
    bool was = g_diagDisabled.exchange(true);
    if (!was) {
        Log("ERROR: exception 0x%08lX in diagnostic code (%s). Diagnostics disabled for the rest of the session, "
            "the game keeps running (an active [experiment] keeps its size, projection and pad).", code, where);
    }
}

}  // namespace qvfr
