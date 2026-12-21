#include "game_settings.h"

#include <windows.h>

#include <shlobj.h>

#include <cctype>
#include <fstream>
#include <iterator>

namespace qvfr::config {

namespace fs = std::filesystem;

namespace {

constexpr wchar_t kFile[] = L"graphicsconfigopenvrdx11.xml";

// The digits after `key=` (or `key="`) in `text`, where the key is not the end of a longer name.
bool FindValue(const std::string& text, const char* key, size_t& pos, size_t& len) {
    const std::string k = std::string(key) + "=";
    for (size_t p = text.find(k); p != std::string::npos; p = text.find(k, p + 1)) {
        if (p > 0 && (isalnum((unsigned char)text[p - 1]) || text[p - 1] == '_')) continue;
        size_t v = p + k.size();
        if (v < text.size() && text[v] == '"') ++v;
        size_t e = v;
        while (e < text.size() && isdigit((unsigned char)text[e])) ++e;
        if (e == v || e - v > 3) return false;
        pos = v;
        len = e - v;
        return true;
    }
    return false;
}

bool ReadAll(const fs::path& file, std::string& text) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}

}  // namespace

fs::path GameGraphicsFile() {
    PWSTR docs = nullptr;
    fs::path p;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) p = fs::path(docs) / L"Automobilista 2" / kFile;
    CoTaskMemFree(docs);
    return p;
}

GameAa ParseGameAa(const std::string& text) {
    GameAa a;
    size_t ap = 0, al = 0, tp = 0, tl = 0;
    if (FindValue(text, "antialias", ap, al) && FindValue(text, "temporalantialiasenabled", tp, tl)) {
        a.found = true;
        a.msaa = std::stoi(text.substr(ap, al));
        a.taa = std::stoi(text.substr(tp, tl));
    }
    return a;
}

GameAa ReadGameAa(const fs::path& file) {
    std::string text;
    if (file.empty() || !ReadAll(file, text)) return {};
    return ParseGameAa(text);
}

std::string SetGameTaa(const fs::path& file, const fs::path& backupDir) {
    const std::string name = file.filename().string();
    std::string text;
    if (file.empty() || !ReadAll(file, text)) return "Could not read " + name + " in Documents\\Automobilista 2";
    size_t ap = 0, al = 0, tp = 0, tl = 0;
    if (!FindValue(text, "antialias", ap, al) || !FindValue(text, "temporalantialiasenabled", tp, tl) || text[ap - 1] != '"' ||
        text[tp - 1] != '"')
        return name + " has no anti-aliasing settings. Start the game once, or choose TAA in its graphics options";
    std::string out = text;
    // The later value first, so the earlier one's position still holds.
    if (ap > tp) {
        out.replace(ap, al, "0");
        out.replace(tp, tl, "1");
    } else {
        out.replace(tp, tl, "1");
        out.replace(ap, al, "0");
    }
    if (out == text) return {};
    const DWORD attrs = GetFileAttributesW(file.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY))
        return name + " is read-only. Clear its read-only mark, or choose TAA in the game's graphics options";

    std::error_code ec;
    fs::create_directories(backupDir, ec);
    if (!fs::copy_file(file, backupDir / file.filename(), fs::copy_options::overwrite_existing, ec))
        return "Could not keep a copy of " + name + " in x64\\qvfr\\backup";
    fs::path tmp = file;
    tmp += L".qvfr.tmp";
    {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        o.write(out.data(), (std::streamsize)out.size());
        o.close();
        if (!o) {
            fs::remove(tmp, ec);
            return "Could not write next to " + name;
        }
    }
    for (int i = 0; i < 20; ++i) {
        if (MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return {};
        Sleep(5);
    }
    const DWORD err = GetLastError();
    fs::remove(tmp, ec);
    return "Could not replace " + name + " (error " + std::to_string(err) + ")";
}

}  // namespace qvfr::config
