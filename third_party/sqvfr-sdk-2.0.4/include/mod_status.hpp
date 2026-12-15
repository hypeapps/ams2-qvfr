// SPDX-License-Identifier: MIT. Part of the Sim-QVFR mod SDK (its LICENSE); the rest of Sim-QVFR is PolyForm
// Noncommercial 1.0.0. Copyright (c) 2026 Williem3.
// A mod's live status lines on the launcher's Mod settings card (settings.json "text" entries with "status": true),
// header-only and outside the ABI: the mod writes status.json beside its own DLL (its mods\<id> folder, or developer
// mode's build folder), which the launcher reads again whenever it changes. Nothing crosses into the core.
//
//   static sqvfr::Status status;            // one per mod
//   status.set("frames", "QVFR on, 90 fps"); // a "text" entry with "key": "frames", "status": true
//
// status.json: { "status": { "<key>": "<line>" } }. The launcher shows up to 160 characters of a line, of up to 64
// lines, from a file of up to 16 KB. Each set() that changes a line rewrites the file (to a temporary, then moved over
// it), so call it when something changes, at most a few times a second, never per draw. Safe from any thread.
#pragma once

#include <windows.h>

#include <cstdio>
#include <map>
#include <mutex>
#include <string>

namespace sqvfr {

class Status {
public:
    // Line `key` (an entry's key: a-z, 0-9 and _) is `text` (UTF-8). False when the file couldn't be written.
    bool set(const char* key, const std::string& text) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!key || !*key)
            return false;
        auto it = lines_.find(key);
        if (it != lines_.end() && it->second == text)
            return true;
        lines_[key] = text.size() > 160 ? text.substr(0, 160) : text;
        return write();
    }
    // No lines (the launcher then says it waits for the mod).
    bool clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        lines_.clear();
        return write();
    }

private:
    static void here() {}

    // <this DLL's folder>\status.json.
    static std::wstring path() {
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(&Status::here), &module))
            return {};
        wchar_t file[MAX_PATH] = {};
        const DWORD n = GetModuleFileNameW(module, file, MAX_PATH);
        if (n == 0 || n >= MAX_PATH)
            return {};
        std::wstring folder(file, n);
        const size_t slash = folder.find_last_of(L"\\/");
        return slash == std::wstring::npos ? std::wstring() : folder.substr(0, slash + 1) + L"status.json";
    }

    static void escape(std::string& out, const std::string& s) {
        out += '"';
        for (unsigned char c : s) {
            if (c == '"' || c == '\\') {
                out += '\\';
                out += static_cast<char>(c);
            } else if (c < 0x20) {
                char u[8];
                std::snprintf(u, sizeof u, "\\u%04x", c);
                out += u;
            } else {
                out += static_cast<char>(c);
            }
        }
        out += '"';
    }

    bool write() {
        if (file_.empty())
            file_ = path();
        if (file_.empty())
            return false;
        std::string json = "{\"status\":{";
        bool first = true;
        for (const auto& [key, text] : lines_) {
            if (!first)
                json += ',';
            first = false;
            escape(json, key);
            json += ':';
            escape(json, text);
        }
        json += "}}\n";
        const std::wstring temp = file_ + L".tmp";
        HANDLE h = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        DWORD written = 0;
        const bool ok = WriteFile(h, json.data(), static_cast<DWORD>(json.size()), &written, nullptr) && written == json.size();
        CloseHandle(h);
        return ok && MoveFileExW(temp.c_str(), file_.c_str(), MOVEFILE_REPLACE_EXISTING);
    }

    std::mutex mutex_;
    std::map<std::string, std::string> lines_;
    std::wstring file_;
};

}  // namespace sqvfr
