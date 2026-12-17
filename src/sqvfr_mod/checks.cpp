#include "checks.h"

#include <bcrypt.h>
#include <psapi.h>

#include <algorithm>
#include <cstdio>
#include <functional>
#include <vector>

namespace sqvfr_mod {

bool ImageHasText(HMODULE module, std::string_view text) {
    if (!module || text.empty())
        return false;
    const auto* base = reinterpret_cast<const uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return false;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    const std::boyer_moore_horspool_searcher searcher(text.begin(), text.end());
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        const DWORD flags = section->Characteristics;
        if (!(flags & IMAGE_SCN_MEM_READ) || !(flags & IMAGE_SCN_CNT_INITIALIZED_DATA))
            continue;
        // The mapped part: VirtualSize, or the raw size for a linker that leaves VirtualSize at 0.
        const DWORD size = section->Misc.VirtualSize ? section->Misc.VirtualSize : section->SizeOfRawData;
        const char* begin = reinterpret_cast<const char*>(base + section->VirtualAddress);
        const char* end = begin + size;
        if (std::search(begin, end, searcher) != end)
            return true;
    }
    return false;
}

StandaloneProxy FindStandaloneProxy() {
    std::vector<HMODULE> modules(512);
    DWORD needed = 0;
    for (;;) {
        const DWORD bytes = static_cast<DWORD>(modules.size() * sizeof(HMODULE));
        if (!EnumProcessModules(GetCurrentProcess(), modules.data(), bytes, &needed))
            return {};
        if (needed <= bytes)
            break;
        modules.resize(needed / sizeof(HMODULE) + 16);
    }
    modules.resize(needed / sizeof(HMODULE));

    for (HMODULE listed : modules) {
        // Pinned while it is read, so another thread can't unload it meanwhile.
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(listed), &module))
            continue;
        std::wstring path(32768, L'\0');
        const DWORD length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
        path.resize(length);
        const size_t slash = path.find_last_of(L"\\/");
        const wchar_t* name = path.c_str() + (slash == std::wstring::npos ? 0 : slash + 1);
        const bool proxy = length && _wcsicmp(name, L"openvr_api.dll") == 0 && ImageHasText(module, kProxyMarker);
        bool passthrough = false;
        if (proxy) {
            using ModeFn = int (*)();
            const auto mode = reinterpret_cast<ModeFn>(GetProcAddress(module, kProxyModeExport));
            passthrough = mode && mode() == 1;
        }
        FreeLibrary(module);
        if (proxy)
            return {path, passthrough};
    }
    return {};
}

FileHash HashFile(const std::wstring& path) {
    FileHash out;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        out.error = "can't open it (error " + std::to_string(GetLastError()) + ")";
        return out;
    }
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0 ||
        BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) < 0) {
        out.error = "BCrypt SHA-256 unavailable";
    } else {
        std::vector<UCHAR> block(1 << 20);
        DWORD read = 0;
        bool failed = false;
        for (;;) {
            if (!ReadFile(file, block.data(), static_cast<DWORD>(block.size()), &read, nullptr)) {
                failed = true;
                break;
            }
            if (!read)
                break;
            if (BCryptHashData(hash, block.data(), read, 0) < 0) {
                failed = true;
                break;
            }
            out.size += read;
        }
        UCHAR digest[32] = {};
        if (failed) {
            out.error = "reading it failed";
        } else if (BCryptFinishHash(hash, digest, sizeof(digest), 0) < 0) {
            out.error = "BCryptFinishHash failed";
        } else {
            char hex[65] = {};
            for (int i = 0; i < 32; ++i)
                std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
            out.sha256 = hex;
            out.ok = true;
        }
    }
    if (hash)
        BCryptDestroyHash(hash);
    if (alg)
        BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(file);
    return out;
}

std::string Utf8(std::wstring_view text) {
    if (text.empty())
        return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr,
                                         nullptr);
    std::string out(size > 0 ? size : 0, '\0');
    if (size > 0)
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}

}  // namespace sqvfr_mod
