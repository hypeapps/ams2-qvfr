// qvfr_resolve_test <exe> [--quiet] [--fail <item>,...]: runs the proxy's resolver on a game exe file without loading
// it (the file is read and laid out by section RVAs by hand; nothing from the game folder runs). Prints every value
// with the way it was found and which modules have all they need; on a known build compares each value with the known
// table and, on the anchors' reference build, with the anchors the proxy checks today; on an unknown build tells whether
// the scan finds the values of a known build (the proxy then takes that table). --fail makes the items fail as missing (as [debug] resolve_fail
// does in the proxy), to see which modules go off.
// Exit code: 0 when every value is found and, on a known build, equal to the table; 1 otherwise; 2 on a bad file.
#include <windows.h>

#include <bcrypt.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "resolve.h"

using namespace qvfr::resolve;

namespace {

struct Anchor {
    const char* name;
    uint32_t rva;
};
const Anchor kAnchors[] = {
#define QVFR_ANCHOR_EXE(file, sha, size)
#define QVFR_ANCHOR(id, rva, desc, pattern) {#id, rva},
#include "generated/anchors_ams2avx.inc"
#undef QVFR_ANCHOR
#undef QVFR_ANCHOR_EXE
};
#define QVFR_ANCHOR(id, rva, desc, pattern)
#define QVFR_ANCHOR_EXE(file, sha, size) sha
const char* const kAnchorSha =
#include "generated/anchors_ams2avx.inc"
    ;
#undef QVFR_ANCHOR
#undef QVFR_ANCHOR_EXE

bool ReadFile(const wchar_t* path, std::vector<uint8_t>& out) {
    FILE* f = _wfopen(path, L"rb");
    if (!f) return false;
    _fseeki64(f, 0, SEEK_END);
    long long n = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    out.resize((size_t)n);
    bool ok = n > 0 && fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

std::string Sha256(const std::vector<uint8_t>& data) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    uint8_t digest[32] = {};
    std::string out;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
        BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0 &&
        BCryptHashData(h, (PUCHAR)data.data(), (ULONG)data.size(), 0) == 0 &&
        BCryptFinishHash(h, digest, sizeof(digest), 0) == 0) {
        char hex[3];
        for (uint8_t b : digest) {
            snprintf(hex, sizeof(hex), "%02x", b);
            out += hex;
        }
    }
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return out;
}

// Lays the file out as the loader would, without relocations: absolute pointers stay relative to ImageBase.
bool Layout(const std::vector<uint8_t>& file, std::vector<uint8_t>& image, uint64_t& imageBase, uint32_t& stamp) {
    if (file.size() < 0x400) return false;
    auto dos = (const IMAGE_DOS_HEADER*)file.data();
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || (size_t)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) > file.size())
        return false;
    auto nt = (const IMAGE_NT_HEADERS64*)(file.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    image.assign(nt->OptionalHeader.SizeOfImage, 0);
    memcpy(image.data(), file.data(), std::min<size_t>(nt->OptionalHeader.SizeOfHeaders, file.size()));
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        size_t n = std::min(sec[i].SizeOfRawData, sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData);
        if ((size_t)sec[i].PointerToRawData + n > file.size() || (size_t)sec[i].VirtualAddress + n > image.size())
            return false;
        memcpy(image.data() + sec[i].VirtualAddress, file.data() + sec[i].PointerToRawData, n);
    }
    imageBase = nt->OptionalHeader.ImageBase;
    stamp = nt->FileHeader.TimeDateStamp;
    return true;
}

std::string FileVersion(const wchar_t* path) {
    DWORD dummy = 0, n = GetFileVersionInfoSizeW(path, &dummy);
    if (!n) return "?";
    std::vector<uint8_t> buf(n);
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!GetFileVersionInfoW(path, 0, n, buf.data()) || !VerQueryValueW(buf.data(), L"\\", (void**)&fi, &len) || !fi)
        return "?";
    char s[64];
    snprintf(s, sizeof(s), "%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
             HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
    return s;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: qvfr_resolve_test <exe> [--quiet] [--fail <item>,...]\n");
        return 2;
    }
    bool quiet = false;
    std::vector<Id> fail;
    for (int a = 2; a < argc; ++a) {
        if (!wcscmp(argv[a], L"--quiet")) {
            quiet = true;
        } else if (!wcscmp(argv[a], L"--fail") && a + 1 < argc) {
            const std::wstring list = argv[++a];
            for (size_t b = 0; b <= list.size();) {
                size_t e = list.find(L',', b);
                if (e == std::wstring::npos) e = list.size();
                std::string name;
                for (size_t k = b; k < e; ++k) name += (char)list[k];
                Id id;
                if (!name.empty() && !Find(name, &id)) {
                    fprintf(stderr, "--fail: no item %s\n", name.c_str());
                    return 2;
                }
                if (!name.empty()) fail.push_back(id);
                b = e + 1;
            }
        } else {
            fprintf(stderr, "unknown argument %ls\n", argv[a]);
            return 2;
        }
    }
    std::vector<uint8_t> file, image;
    uint64_t imageBase = 0;
    uint32_t stamp = 0;
    if (!ReadFile(argv[1], file) || !Layout(file, image, imageBase, stamp)) {
        fprintf(stderr, "%ls: not a readable PE32+ file\n", argv[1]);
        return 2;
    }
    const std::string sha = Sha256(file);
    const KnownBuild* known = FindKnownBuild(sha);
    printf("File: %ls\nSize %zu B, version %s, PE TimeDateStamp 0x%08X, SHA256 %s (%s)\n", argv[1], file.size(),
           FileVersion(argv[1]).c_str(), stamp, sha.c_str(), known ? "known build" : "unknown build");

    Result r = Run({image.data(), image.size(), imageBase}, fail);
    if (!r.imageError.empty()) {
        printf("Resolver: image not usable: %s\n", r.imageError.c_str());
        return 2;
    }

    int bad = 0, differ = 0;
    int byStatus[6] = {};
    for (size_t i = 0; i < kCount; ++i) {
        const Id id = (Id)i;
        const Item& it = r.items[i];
        ++byStatus[(int)it.status];
        if (it.status != Status::Ok && it.status != Status::Runtime) ++bad;
        std::string cmp;
        if (known) {
            const KnownValue* kv = nullptr;
            for (size_t k = 0; k < known->count; ++k)
                if (known->values[k].id == id) kv = &known->values[k];
            if (!kv) {
                cmp = "  [no known value]";
            } else if (it.status == Status::Ok && it.value == kv->value) {
                cmp = "  = known";
            } else if (it.status == Status::Runtime &&
                       std::find(it.candidates.begin(), it.candidates.end(), kv->value) != it.candidates.end()) {
                cmp = "  = known (one of the candidates)";
            } else {
                char s[64];
                snprintf(s, sizeof(s), "  DIFFERS: known 0x%llX", (unsigned long long)kv->value);
                cmp = s;
                ++differ;
            }
        }
        if (!quiet || it.status != Status::Ok || cmp.rfind("  =", 0) != 0)
            printf("%-24s %-8s %-9s 0x%-9llX hits %-2u %5.1f ms  %s%s%s%s\n", Name(id), Name(ModuleOf(id)),
                   Name(it.status), (unsigned long long)it.value, it.hits, it.ms, it.how.c_str(),
                   it.note.empty() ? "" : " | ", it.note.c_str(), cmp.c_str());
    }

    // Today's anchors (same names as the items) against the scan on the reference build.
    int anchorDiff = 0, anchorMissing = 0;
    const bool anchorBuild = sha == kAnchorSha;
    if (anchorBuild) {
        for (const Anchor& a : kAnchors) {
            int found = -1;
            for (size_t i = 0; i < kCount; ++i)
                if (!strcmp(Name((Id)i), a.name)) found = (int)i;
            if (found < 0) {
                printf("Anchor %s: no resolver item\n", a.name);
                ++anchorMissing;
            } else if (const Item& f = r.items[found];
                       f.status == Status::Ok ? f.value != a.rva
                       : f.status != Status::Runtime || std::find(f.candidates.begin(), f.candidates.end(), a.rva) == f.candidates.end()) {
                printf("Anchor %s: RVA 0x%X, resolver 0x%llX (%s)\n", a.name, a.rva,
                       (unsigned long long)r.items[found].value, Name(r.items[found].status));
                ++anchorDiff;
            }
        }
    }

    printf("\nResolver: %zu items in %.1f ms: %d ok, %d missing, %d ambiguous, %d mismatch, %d blocked, %d picked in the "
           "game\n",
           kCount, r.ms, byStatus[0], byStatus[1], byStatus[2], byStatus[3], byStatus[4], byStatus[5]);
    printf("Modules:\n");
    for (int m = 0; m < kModules; ++m) {
        if ((Module)m == Module::Check) continue;
        std::string lacks;
        for (size_t i = 0; i < kCount; ++i) {
            const Status st = r.items[i].status;
            if (Needs((Module)m, (Id)i) && st != Status::Ok && st != Status::Runtime)
                lacks += std::string(lacks.empty() ? "" : ", ") + Name((Id)i);
        }
        printf("  %-10s %s%s\n", Name((Module)m), lacks.empty() ? "complete" : "INCOMPLETE, needs ", lacks.c_str());
    }
    if (!known && fail.empty()) {
        const KnownBuild* same = MatchKnownBuild("", r);
        if (same)
            printf("Same values as the known build %.8s... (%s): the proxy takes its table\n", same->sha256, same->file);
        else
            printf("The values of no known build: an unverified build\n");
    }
    if (known)
        printf("Known build: %d values differ from the table%s", differ, anchorBuild ? "" : "\n");
    if (anchorBuild)
        printf("; anchors: %zu, %d differ, %d without an item\n", std::size(kAnchors), anchorDiff, anchorMissing);
    return bad || differ || anchorDiff || anchorMissing ? 1 : 0;
}
