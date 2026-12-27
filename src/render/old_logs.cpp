#include "old_logs.h"

#include <algorithm>
#include <system_error>
#include <utility>

namespace qvfr {

namespace {

bool SessionLogName(const std::wstring& name) {
    constexpr size_t kStampEnd = 20;  // qvfr_YYYYMMDD_HHMMSS
    if (name.size() < kStampEnd + 6 || name.rfind(L"qvfr_", 0) != 0 || name[13] != L'_' || name[kStampEnd] != L'_' ||
        name.compare(name.size() - 4, 4, L".log") != 0)
        return false;
    for (size_t i = 5; i < kStampEnd; ++i)
        if (i != 13 && (name[i] < L'0' || name[i] > L'9')) return false;
    return true;
}

}  // namespace

std::vector<std::wstring> OldLogs(std::vector<std::wstring> names, size_t keep) {
    std::vector<std::wstring> logs;
    for (std::wstring& n : names)
        if (SessionLogName(n)) logs.push_back(std::move(n));
    std::sort(logs.begin(), logs.end());
    const size_t old = logs.size() + 1 > keep ? logs.size() + 1 - keep : 0;
    logs.resize(std::min(old, logs.size()));
    return logs;
}

void RemoveOldLogs(const std::filesystem::path& dir, size_t keep) noexcept {
    try {
        std::vector<std::wstring> names;
        std::error_code ec;
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
            names.push_back(it->path().filename().wstring());
        for (const std::wstring& name : OldLogs(std::move(names), keep)) std::filesystem::remove(dir / name, ec);
    } catch (...) {
    }
}

}  // namespace qvfr
