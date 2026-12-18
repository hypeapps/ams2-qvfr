// The performance overlay's Linux sources under Wine: see perf_wine.h.
#include "perf_wine.h"

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "common.h"

namespace qvfr::perf::wine {

namespace {

constexpr double kGb = 1073741824.0;
constexpr wchar_t kHost[] = L"\\\\?\\unix";  // Wine's prefix for a host path

// A host file's text (at most 64 KiB), empty when it does not open. /proc and /sys files report no size, so read to
// the end.
std::string ReadText(const std::wstring& path) {
    std::string s;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return s;
    char buffer[4096];
    DWORD got = 0;
    while (s.size() < 65536 && ReadFile(h, buffer, sizeof(buffer), &got, nullptr) && got) s.append(buffer, got);
    CloseHandle(h);
    return s;
}

// The number at the start of a host file (base 16 reads sysfs's "0x1002").
bool ReadNumber(const std::wstring& path, long long& out, int base = 10) {
    const std::string s = ReadText(path);
    if (s.empty()) return false;
    char* end = nullptr;
    const long long n = strtoll(s.c_str(), &end, base);
    if (end == s.c_str()) return false;
    out = n;
    return true;
}

}  // namespace

bool Running() {
    static const bool wine = [] {
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll && GetProcAddress(ntdll, "wine_get_version")) return true;
        return !ReadText(std::wstring(kHost) + L"\\proc\\stat").empty();  // a Wine that hides its exports
    }();
    return wine;
}

void Cpu::Read(Snapshot& v) {
    const std::string s = ReadText(std::wstring(kHost) + L"\\proc\\stat");
    if (s.empty()) return;
    // "cpu  user nice system idle iowait irq softirq steal ..." for all processors, then "cpuN ..." for each online one.
    std::vector<uint64_t> busy(busy_.size()), total(total_.size());
    std::vector<bool> seen;
    size_t at = 0;
    while (at < s.size()) {
        size_t eol = s.find('\n', at);
        if (eol == std::string::npos) eol = s.size();
        const std::string line = s.substr(at, eol - at);
        at = eol + 1;
        if (line.compare(0, 3, "cpu")) break;  // the processor lines come first
        size_t slot = 0;
        if (line.size() > 3 && line[3] != ' ') {
            char* end = nullptr;
            const unsigned long n = strtoul(line.c_str() + 3, &end, 10);
            if (end == line.c_str() + 3 || n >= 1024) continue;
            slot = n + 1;
        }
        unsigned long long f[8] = {};
        if (sscanf_s(line.c_str(), "%*s %llu %llu %llu %llu %llu %llu %llu %llu", &f[0], &f[1], &f[2], &f[3], &f[4],
                     &f[5], &f[6], &f[7]) < 4)
            continue;
        const uint64_t idle = f[3] + f[4];  // idle + iowait, as Windows counts idle time
        const uint64_t work = f[0] + f[1] + f[2] + f[5] + f[6] + f[7];
        if (busy.size() <= slot) {
            busy.resize(slot + 1, 0);
            total.resize(slot + 1, 0);
        }
        if (seen.size() <= slot) seen.resize(slot + 1, false);
        busy[slot] = work;
        total[slot] = work + idle;
        seen[slot] = true;
    }
    for (size_t slot = 0; slot < seen.size(); ++slot) {
        if (!seen[slot] || slot >= busy_.size() || total[slot] <= total_[slot] || busy[slot] < busy_[slot]) continue;
        const double load = 100.0 * (double)(busy[slot] - busy_[slot]) / (double)(total[slot] - total_[slot]);
        if (slot == 0) {
            v.cpuLoad = load;
            continue;
        }
        if (v.cores.size() < slot) v.cores.resize(slot, 0.0f);
        v.cores[slot - 1] = (float)load;
    }
    if (!logged_ && seen.size() > 1) {
        logged_ = true;
        Log("Performance overlay: processor load from the host's /proc/stat (Wine), %zu logical processors",
            seen.size() - 1);
    }
    busy_ = std::move(busy);
    total_ = std::move(total);
}

void Gpu::Find(unsigned vendor, unsigned device) {
    tried_ = true;
    std::wstring only;
    int cards = 0;  // every GPU, not only amdgpu's
    for (int i = 0; i < 16 && dev_.empty(); ++i) {
        const std::wstring dev = std::wstring(kHost) + L"\\sys\\class\\drm\\card" + std::to_wstring(i) + L"\\device";
        long long ven = 0, id = 0, busy = 0;
        if (!ReadNumber(dev + L"\\vendor", ven, 16) || !ReadNumber(dev + L"\\device", id, 16)) continue;
        ++cards;
        if (!ReadNumber(dev + L"\\gpu_busy_percent", busy)) continue;  // amdgpu only
        only = dev;
        if ((unsigned)ven == vendor && (unsigned)id == device) dev_ = dev;
    }
    // DXVK can report other PCI IDs than the card's: take the amdgpu card without a match only when it is the only GPU.
    if (dev_.empty() && cards == 1) dev_ = only;
    if (dev_.empty()) {
        Log("Performance overlay: no amdgpu card for the adapter %04X:%04X in /sys/class/drm (Wine); no GPU load, "
            "clock, temperature and video memory in use", vendor, device);
        return;
    }
    WIN32_FIND_DATAW fd{};
    const HANDLE find = FindFirstFileW((dev_ + L"\\hwmon\\hwmon*").c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE) {
        hwmon_ = dev_ + L"\\hwmon\\" + fd.cFileName;
        FindClose(find);
    }
    char path[512] = {};
    WideCharToMultiByte(CP_UTF8, 0, dev_.c_str() + wcslen(kHost), -1, path, sizeof(path) - 1, nullptr, nullptr);
    for (char* c = path; *c; ++c)
        if (*c == '\\') *c = '/';
    Log("Performance overlay: GPU %04X:%04X from amdgpu's files in %s (Wine), hwmon %s", vendor, device, path,
        hwmon_.empty() ? "not found (no temperature and clock)" : "found");
}

void Gpu::Read(Snapshot& v, unsigned vendor, unsigned device) {
    if (!tried_) Find(vendor, device);
    if (dev_.empty()) return;
    long long n = 0;
    if (v.gpuLoad < 0 && ReadNumber(dev_ + L"\\gpu_busy_percent", n)) v.gpuLoad = (int)n;
    if (v.vramUsedGb < 0 && ReadNumber(dev_ + L"\\mem_info_vram_used", n)) v.vramUsedGb = (double)n / kGb;
    if (v.vramTotalGb < 0 && ReadNumber(dev_ + L"\\mem_info_vram_total", n)) v.vramTotalGb = (double)n / kGb;
    if (hwmon_.empty()) return;
    if (v.gpuTempC < 0 && ReadNumber(hwmon_ + L"\\temp1_input", n)) v.gpuTempC = (int)(n / 1000);  // millidegrees
    if (v.gpuClockMhz < 0 && ReadNumber(hwmon_ + L"\\freq1_input", n)) v.gpuClockMhz = (int)(n / 1000000);  // Hz
}

}  // namespace qvfr::perf::wine
