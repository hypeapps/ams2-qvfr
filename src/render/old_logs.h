// Removes the oldest session logs at a start, so that the log folder doesn't grow without end.
#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace qvfr {

// Session logs kept in the log folder, this start's among them.
inline constexpr size_t kKeepLogs = 30;

// The names to remove so that `keep` logs stay with the one this start opens, the oldest first. Only names the mod
// gives (qvfr_YYYYMMDD_HHMMSS_<exe>.log) count: a saved or renamed copy (qvfr_mine.log) stays.
std::vector<std::wstring> OldLogs(std::vector<std::wstring> names, size_t keep);

// Called before this start's log is opened. Never throws; a log that can't be removed (open, read-only) stays.
void RemoveOldLogs(const std::filesystem::path& dir, size_t keep = kKeepLogs) noexcept;

}  // namespace qvfr
