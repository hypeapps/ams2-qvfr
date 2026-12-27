#include "update.h"

#include <windows.h>

#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>

#include "files.h"
#include "json.h"

namespace qvfr::config {

namespace fs = std::filesystem;

namespace {

constexpr wchar_t kApiHost[] = L"api.github.com";
constexpr wchar_t kReleasesPath[] = L"/repos/hypeapps/ams2-qvfr/releases?per_page=30";
constexpr char kDownloadPrefix[] = "https://github.com/hypeapps/ams2-qvfr/releases/download/";
constexpr char kPagePrefix[] = "https://github.com/hypeapps/ams2-qvfr/releases/";
constexpr wchar_t kManifest[] = L"backup.txt";  // in each backup: "version <v>", then "R <file>" or "A <file>" lines

struct Parsed {
    std::vector<int> numbers;
    std::string label;
};

bool ParseVersion(std::string v, Parsed& out) {
    if (!v.empty() && (v[0] == 'v' || v[0] == 'V')) v.erase(0, 1);
    const size_t dash = v.find('-');
    const std::string nums = v.substr(0, dash);
    out = {};
    if (dash != std::string::npos) {
        out.label = v.substr(dash + 1);
        if (out.label.empty()) return false;
        for (char c : out.label)
            if (!isalnum((unsigned char)c) && c != '.') return false;
    }
    size_t i = 0;
    while (i < nums.size()) {
        if (!isdigit((unsigned char)nums[i])) return false;
        int n = 0;
        size_t digits = 0;
        for (; i < nums.size() && isdigit((unsigned char)nums[i]); ++i, ++digits) n = (std::min)(n * 10 + (nums[i] - '0'), 1000000);
        out.numbers.push_back(n);
        if (i < nums.size()) {
            if (nums[i] != '.' || i + 1 == nums.size()) return false;
            ++i;
        }
    }
    return !out.numbers.empty();
}

// A label as its letters and the number after them ("alpha3" -> alpha, 3; "alpha" -> alpha, 0).
int CompareLabels(const std::string& a, const std::string& b) {
    auto split = [](const std::string& l, std::string& word, long& n) {
        size_t i = 0;
        while (i < l.size() && !isdigit((unsigned char)l[i])) ++i;
        word = l.substr(0, i);
        n = i < l.size() ? std::atol(l.c_str() + i) : 0;
    };
    std::string wa, wb;
    long na = 0, nb = 0;
    split(a, wa, na);
    split(b, wb, nb);
    if (const int c = _stricmp(wa.c_str(), wb.c_str())) return c < 0 ? -1 : 1;
    return na < nb ? -1 : na > nb ? 1 : 0;
}

std::wstring Wide(const std::string& s) {
    std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), (int)w.size());
    return w;
}

std::string Utf8(const std::wstring& w) {
    std::string s(WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), (int)s.size(), nullptr, nullptr);
    return s;
}

bool SafeUrl(const std::string& url, const char* prefix) {
    const size_t n = strlen(prefix);
    if (url.size() <= n || url.size() > 512 || url.compare(0, n, prefix) != 0 || url.find("..") != std::string::npos)
        return false;
    return std::all_of(url.begin() + (std::ptrdiff_t)n, url.end(), [](char c) {
        return isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '/' || c == '+';
    });
}

bool IsHex64(const std::string& s) {
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return isdigit((unsigned char)c) || (c >= 'a' && c <= 'f'); });
}

// GET over HTTPS (WinHTTP, the system's proxy settings, redirects followed). `sink` gets the body as it comes and
// returns false to stop.
bool HttpGet(const std::wstring& url, const wchar_t* headers, const std::function<bool(const char*, size_t)>& sink,
             std::string& error) {
    wchar_t host[256] = {}, path[2048] = {}, extra[1024] = {};
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host;
    uc.dwHostNameLength = (DWORD)std::size(host);
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = (DWORD)std::size(path);
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = (DWORD)std::size(extra);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) {
        error = "Not an HTTPS address";
        return false;
    }
    const std::wstring object = std::wstring(path) + extra;
    HINTERNET session = WinHttpOpen(L"ams2-qvfr-config", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET connect = session ? WinHttpConnect(session, host, uc.nPort, 0) : nullptr;
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", object.c_str(), nullptr, WINHTTP_NO_REFERER,
                                                     WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                                : nullptr;
    bool ok = false;
    if (request) {
        // A slow connection can stall a download for a while: two minutes without data before it fails.
        WinHttpSetTimeouts(request, 10000, 10000, 10000, 120000);
        DWORD status = 0, size = sizeof(status);
        if (WinHttpSendRequest(request, headers ? headers : WINHTTP_NO_ADDITIONAL_HEADERS, headers ? (DWORD)-1 : 0,
                               WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(request, nullptr) &&
            WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                &status, &size, WINHTTP_NO_HEADER_INDEX)) {
            if (status != 200) {
                error = "GitHub answered " + std::to_string(status);
            } else {
                ok = true;
                std::vector<char> buf(64 * 1024);
                for (;;) {
                    DWORD read = 0;
                    if (!WinHttpReadData(request, buf.data(), (DWORD)buf.size(), &read)) {
                        error = "The download stopped (error " + std::to_string(GetLastError()) + ")";
                        ok = false;
                        break;
                    }
                    if (read == 0) break;
                    if (!sink(buf.data(), read)) {
                        ok = false;
                        break;
                    }
                }
            }
        } else {
            error = "GitHub could not be reached (error " + std::to_string(GetLastError()) + ")";
        }
    } else {
        error = "GitHub could not be reached (error " + std::to_string(GetLastError()) + ")";
    }
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    if (session) WinHttpCloseHandle(session);
    return ok;
}

std::string Sha256File(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return {};
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    std::string out;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
        BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
        std::vector<char> buf(1 << 20);
        while (in) {
            in.read(buf.data(), (std::streamsize)buf.size());
            if (in.gcount() > 0) BCryptHashData(h, (PUCHAR)buf.data(), (ULONG)in.gcount(), 0);
        }
        unsigned char d[32];
        if (BCryptFinishHash(h, d, 32, 0) == 0) {
            char hex[3];
            for (unsigned char b : d) {
                snprintf(hex, sizeof(hex), "%02x", b);
                out += hex;
            }
        }
    }
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return out;
}

// Windows' own tar.exe (System32) unpacks the zip; nothing from the download runs.
bool Unpack(const fs::path& zip, const fs::path& into, std::string& error) {
    wchar_t system[MAX_PATH] = {};
    GetSystemDirectoryW(system, MAX_PATH);
    const fs::path tar = fs::path(system) / L"tar.exe";
    std::wstring cmd = L"\"" + tar.wstring() + L"\" -xf \"" + zip.wstring() + L"\" -C \"" + into.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(tar.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        error = "Windows' tar.exe could not start (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    CloseHandle(pi.hThread);
    DWORD code = 1;
    if (WaitForSingleObject(pi.hProcess, 120000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hProcess);
    if (code != 0) error = "The zip could not be unpacked (tar.exe exit " + std::to_string(code) + ")";
    return code == 0;
}

fs::path GameRoot(const fs::path& modDir) { return modDir.parent_path().parent_path(); }
fs::path UpdateDir(const fs::path& modDir) { return modDir / L"update"; }

std::wstring Lower(std::wstring s) {
    for (wchar_t& c : s) c = towlower(c);
    return s;
}

// Files of the player and of the GUI's own work that an install never replaces (relative to the game folder).
bool Protected(const std::wstring& rel) {
    const std::wstring l = Lower(rel);
    return l == L"x64\\qvfr\\qvfr.ini" || l.rfind(L"x64\\qvfr\\logs\\", 0) == 0 || l.rfind(L"x64\\qvfr\\update\\", 0) == 0 ||
           l.rfind(L"x64\\qvfr\\backup\\", 0) == 0 || l.rfind(L"x64\\qvfr\\profiles\\", 0) == 0;
}

std::string FolderName(const std::string& version) {
    std::string s;
    for (char c : version)
        if (isalnum((unsigned char)c) || c == '.' || c == '-') s += c;
    return s.empty() ? "unknown" : s;
}

std::string LastError(const char* what, const std::wstring& rel) {
    return std::string(what) + " " + Utf8(rel) + " (error " + std::to_string(GetLastError()) + ")";
}

bool Move(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED) != 0;
}

// Puts `puts` (relative to the game folder) from `source` into the game folder and moves `removes` out of it; every file
// replaced or removed goes into `backupDir` first, listed in its backup.txt. A failure puts everything back.
InstallResult Apply(const fs::path& root, const fs::path& source, const std::vector<std::wstring>& puts,
                    const std::vector<std::wstring>& removes, const fs::path& backupDir, const std::string& version) {
    InstallResult r;
    std::error_code ec;
    fs::remove_all(backupDir, ec);
    fs::create_directories(backupDir, ec);
    struct Done {
        std::wstring rel;
        bool hadOld, removed;
    };
    std::vector<Done> done;
    auto rollback = [&] {
        for (auto it = done.rbegin(); it != done.rend(); ++it) {
            const fs::path target = root / it->rel;
            if (!it->removed) Move(target, source / it->rel);
            if (it->hadOld) Move(backupDir / it->rel, target);
        }
        fs::remove_all(backupDir, ec);
        r.files = 0;
    };
    for (const std::wstring& rel : puts) {
        const fs::path target = root / rel;
        const bool hadOld = fs::exists(target, ec);
        if (hadOld && !Move(target, backupDir / rel)) {
            r.error = LastError("Could not move aside", rel) + ". Is a file of the mod open?";
            rollback();
            return r;
        }
        if (!Move(source / rel, target)) {
            r.error = LastError("Could not put in place", rel);
            if (hadOld) Move(backupDir / rel, target);
            rollback();
            return r;
        }
        done.push_back({rel, hadOld, false});
        ++r.files;
    }
    for (const std::wstring& rel : removes) {
        const fs::path target = root / rel;
        if (!fs::exists(target, ec)) continue;
        if (!Move(target, backupDir / rel)) {
            r.error = LastError("Could not move aside", rel);
            rollback();
            return r;
        }
        done.push_back({rel, true, true});
    }
    std::string list = "version " + version + "\r\n";
    for (const Done& d : done) list += (d.hadOld ? "R " : "A ") + Utf8(d.rel) + "\r\n";
    std::ofstream out(backupDir / kManifest, std::ios::binary);
    out << list;
    out.close();
    if (!out) {
        r.error = "Could not write the backup's list of files";
        rollback();
        return r;
    }
    r.ok = true;
    return r;
}

struct Manifest {
    std::string version;
    std::vector<std::wstring> replaced, added;
};

bool ReadManifest(const fs::path& backupDir, Manifest& m) {
    std::ifstream in(backupDir / kManifest, std::ios::binary);
    if (!in) return false;
    m = {};
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("version ", 0) == 0) m.version = line.substr(8);
        else if (line.size() > 2 && (line[0] == 'R' || line[0] == 'A') && line[1] == ' ') {
            const std::wstring rel = Wide(line.substr(2));
            // Only files of the game folder's x64\, never one the install leaves alone.
            if (Lower(rel).rfind(L"x64\\", 0) != 0 || rel.find(L"..") != std::wstring::npos || Protected(rel)) continue;
            (line[0] == 'R' ? m.replaced : m.added).push_back(rel);
        }
    }
    return true;
}

std::string NotHere(const fs::path& modDir) {
    std::error_code ec;
    if (_wcsicmp(modDir.filename().c_str(), L"qvfr") != 0 || _wcsicmp(modDir.parent_path().filename().c_str(), L"x64") != 0 ||
        !fs::exists(GameRoot(modDir) / L"AMS2AVX.exe", ec))
        return "The settings are not in the game's x64\\qvfr folder, so they cannot update the mod.";
    if (GameRunning()) return "Close the game first: it has the mod's files open.";
    return {};
}

}  // namespace

const char* CurrentVersion() {
#ifdef QVFR_VERSION
    return QVFR_VERSION;
#else
    return "dev";
#endif
}

bool UpdatesAvailableInThisBuild() {
#ifdef QVFR_DIAG_BUILD
    return false;
#else
    return ValidVersion(CurrentVersion());
#endif
}

bool ValidVersion(const std::string& version) {
    Parsed p;
    return ParseVersion(version, p);
}

bool PreRelease(const std::string& version) {
    Parsed p;
    return ParseVersion(version, p) && !p.label.empty();
}

int CompareVersions(const std::string& a, const std::string& b) {
    Parsed pa, pb;
    ParseVersion(a, pa);
    ParseVersion(b, pb);
    for (size_t i = 0; i < (std::max)(pa.numbers.size(), pb.numbers.size()); ++i) {
        const int x = i < pa.numbers.size() ? pa.numbers[i] : 0, y = i < pb.numbers.size() ? pb.numbers[i] : 0;
        if (x != y) return x < y ? -1 : 1;
    }
    if (pa.label.empty() != pb.label.empty()) return pa.label.empty() ? 1 : -1;
    return CompareLabels(pa.label, pb.label);
}

bool TrustedDownload(const std::string& url) { return SafeUrl(url, kDownloadPrefix); }
bool TrustedPage(const std::string& url) { return SafeUrl(url, kPagePrefix); }

bool NewestRelease(const std::string& text, const std::string& current, bool preReleases, Release& out) {
    json::Value root;
    if (!json::Parse(text, root) || root.type != json::Value::Type::Array) return false;
    bool found = false;
    for (const json::Value& r : root.items) {
        if (r.type != json::Value::Type::Object || r.Flag("draft")) continue;
        std::string version = r.Str("tag_name");
        if (!ValidVersion(version) || version[0] != 'v') continue;
        version.erase(0, 1);
        if ((!preReleases && (PreRelease(version) || r.Flag("prerelease"))) || CompareVersions(version, current) <= 0) continue;
        if (found && CompareVersions(version, out.version) <= 0) continue;
        const json::Value* assets = r.Find("assets");
        if (!assets || assets->type != json::Value::Type::Array) continue;
        const std::string zipName = "ams2-qvfr-" + version + ".zip";
        for (const json::Value& a : assets->items) {
            const std::string digest = a.Str("digest"), url = a.Str("browser_download_url");
            const json::Value* size = a.Find("size");
            if (a.Str("name") != zipName || digest.rfind("sha256:", 0) != 0 || !IsHex64(digest.substr(7)) || !size ||
                size->type != json::Value::Type::Number || !TrustedDownload(url))
                continue;
            out = {version, TrustedPage(r.Str("html_url")) ? r.Str("html_url") : std::string(), url, digest.substr(7),
                   std::strtoull(size->text.c_str(), nullptr, 10)};
            found = out.size > 0;
            break;
        }
    }
    return found;
}

bool FetchReleases(std::string& body, std::string& error) {
    body.clear();
    const bool ok = HttpGet(std::wstring(L"https://") + kApiHost + kReleasesPath, L"Accept: application/vnd.github+json\r\n",
                            [&](const char* d, size_t n) {
                                body.append(d, n);
                                if (body.size() <= 8u * 1024 * 1024) return true;
                                error = "GitHub's answer is too long";
                                return false;
                            },
                            error);
    return ok;
}

InstallResult InstallZip(const fs::path& modDir, const fs::path& zip, const std::string& oldVersion) {
    InstallResult r;
    if (!(r.error = NotHere(modDir)).empty()) return r;
    const fs::path root = GameRoot(modDir), staged = UpdateDir(modDir) / L"staged";
    std::error_code ec;
    fs::remove_all(staged, ec);
    fs::create_directories(staged, ec);
    if (!Unpack(zip, staged, r.error)) return r;
    // Every file under x64\, the proxy and the GUI among them; nothing but plain files.
    std::vector<std::wstring> puts;
    bool proxy = false, gui = false;
    for (auto it = fs::recursive_directory_iterator(staged, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_directory(ec)) continue;
        const std::wstring rel = fs::relative(it->path(), staged, ec).wstring();
        if (!it->is_regular_file(ec) || it->is_symlink(ec) || Lower(rel).rfind(L"x64\\", 0) != 0) {
            r.error = "The zip has a file outside x64: " + Utf8(rel) + ". Nothing changed.";
            return r;
        }
        if (Protected(rel)) continue;
        proxy |= Lower(rel) == L"x64\\openvr_api.dll";
        gui |= Lower(rel) == L"x64\\qvfr\\qvfr_config.exe";
        puts.push_back(rel);
    }
    if (ec || !proxy || !gui) {
        r.error = "The zip is not a package of the mod. Nothing changed.";
        return r;
    }
    if (GameRunning()) {
        r.error = "Close the game first: it has the mod's files open.";
        return r;
    }
    r = Apply(root, staged, puts, {}, UpdateDir(modDir) / Wide("backup-" + FolderName(oldVersion)), oldVersion);
    if (!r.ok) r.error += ". Nothing changed.";
    fs::remove_all(staged, ec);
    return r;
}

InstallResult InstallRelease(const fs::path& modDir, const Release& release, const std::string& oldVersion,
                             const std::function<void(unsigned long long)>& progress) {
    InstallResult r;
    if (!(r.error = NotHere(modDir)).empty()) return r;
    if (!TrustedDownload(release.zipUrl) || !IsHex64(release.sha256) || !release.size) {
        r.error = "The release has no zip to install from here.";
        return r;
    }
    std::error_code ec;
    fs::create_directories(UpdateDir(modDir), ec);
    const fs::path zip = UpdateDir(modDir) / Wide("ams2-qvfr-" + FolderName(release.version) + ".zip");
    {
        std::ofstream out(zip, std::ios::binary | std::ios::trunc);
        if (!out) {
            r.error = "Could not write into x64\\qvfr\\update.";
            return r;
        }
        unsigned long long got = 0;
        const bool ok = HttpGet(Wide(release.zipUrl), nullptr,
                                [&](const char* d, size_t n) {
                                    if (got + n > release.size) {
                                        r.error = "The download is larger than GitHub said.";
                                        return false;
                                    }
                                    out.write(d, (std::streamsize)n);
                                    got += n;
                                    if (progress) progress(got);
                                    return (bool)out;
                                },
                                r.error);
        out.close();
        if (!ok || !out || got != release.size) {
            if (r.error.empty()) r.error = "The download is incomplete.";
            fs::remove(zip, ec);
            return r;
        }
    }
    if (Sha256File(zip) != release.sha256) {
        fs::remove(zip, ec);
        r.error = "The download does not match its SHA-256 on GitHub. Nothing changed.";
        return r;
    }
    r = InstallZip(modDir, zip, oldVersion);
    fs::remove(zip, ec);
    return r;
}

bool FindBackup(const fs::path& modDir, Backup& backup) {
    std::error_code ec;
    fs::file_time_type best{};
    bool found = false;
    for (const auto& e : fs::directory_iterator(UpdateDir(modDir), ec)) {
        if (!e.is_directory(ec) || e.path().filename().wstring().rfind(L"backup-", 0) != 0) continue;
        Manifest m;
        if (!ReadManifest(e.path(), m) || m.version.empty()) continue;
        const auto t = fs::last_write_time(e.path() / kManifest, ec);
        if (!found || t > best) {
            best = t;
            backup = {e.path(), m.version};
            found = true;
        }
    }
    return found;
}

InstallResult RestoreBackup(const fs::path& modDir, const Backup& backup, const std::string& currentVersion) {
    InstallResult r;
    if (!(r.error = NotHere(modDir)).empty()) return r;
    Manifest m;
    if (!ReadManifest(backup.dir, m)) {
        r.error = "The backup has no list of its files.";
        return r;
    }
    std::error_code ec;
    for (const std::wstring& rel : m.replaced)
        if (!fs::exists(backup.dir / rel, ec)) {
            r.error = "The backup misses " + Utf8(rel) + ". Nothing changed.";
            return r;
        }
    fs::path into = UpdateDir(modDir) / Wide("backup-" + FolderName(currentVersion));
    if (fs::equivalent(into, backup.dir, ec)) into += L"-current";
    r = Apply(GameRoot(modDir), backup.dir, m.replaced, m.added, into, currentVersion);
    if (!r.ok) {
        r.error += ". Nothing changed.";
        return r;
    }
    fs::remove_all(backup.dir, ec);
    return r;
}

void CleanUpdateFolder(const fs::path& modDir) {
    Backup keep;
    const bool have = FindBackup(modDir, keep);
    std::error_code ec;
    std::vector<fs::path> drop;
    for (const auto& e : fs::directory_iterator(UpdateDir(modDir), ec))
        if (!have || !fs::equivalent(e.path(), keep.dir, ec)) drop.push_back(e.path());
    for (const fs::path& p : drop) fs::remove_all(p, ec);
}

}  // namespace qvfr::config
