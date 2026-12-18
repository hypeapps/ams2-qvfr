#include "status.h"

#include <algorithm>
#include <ctime>
#include <utility>

#include "mod_api.h"
#include "mod_status.hpp"

namespace sqvfr_mod {

std::string ClockNow() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char b[8];
    std::strftime(b, sizeof b, "%H:%M", &tm);
    return b;
}

std::string StateStarting(const std::string& clock) { return "Starting at " + clock; }

std::string StateOn(const std::string& clock, unsigned outerW, unsigned outerH, unsigned focusW, unsigned focusH,
                    const char* multiView) {
    return "On since " + clock + ": outer " + std::to_string(outerW) + " x " + std::to_string(outerH) + ", focus " +
           std::to_string(focusW) + " x " + std::to_string(focusH) + ", " + multiView;
}

std::string StateOlderProxy() {
    return "Off: an older AMS2 QVFR standalone release in x64 renders the game itself. Update the standalone release "
           "or uninstall it to use this mod.";
}

std::string StateWithoutQvfr(const std::string& clock) {
    return "Off at " + clock + ": Sim-QVFR started the game without QVFR.";
}

std::string StateNewGameBuild(const std::string& clock) {
    return "Off at " + clock + ": this AMS2 build is new to this mod version. Check for a mod update.";
}

std::string StateUnusableLayout(const std::string& clock) {
    return "Off at " + clock + ": the launch's focus area or sizes can't be used (the session log says which).";
}

std::string StateStopped(const std::string& clock) {
    return "Stopped at " + clock + " after an error in the render library. Please report it with the logs.";
}

std::string UpscalingStatus(const Upscaling& u, bool gameTaaMissing, bool dlss5ModelMissing, bool fsrFilesMissing) {
    if (!u.on) return "Off: the game's own TAA or MSAA";
    if (fsrFilesMissing && u.upscaler == 1)
        return "Off: AMD FSR needs amd_fidelityfx_*_dx12.dll, which Sim-QVFR's layer folder lacks. Update Sim-QVFR";
    if (gameTaaMissing)
        return "On, but the game ran 90 s without TAA: turn TAA on and MSAA off in the game's graphics options";
    std::string s = DescribeUpscaling(u);
    if (s.rfind("on: ", 0) == 0) s = "On: " + s.substr(4);
    if (dlss5ModelMissing && u.dlss5 && u.upscaler == 0) s += "; DLSS5 needs nvngx_dlssnr.dll beside the mod's DLL";
    return s;
}

int MultiViewAnswer(bool started, int libraryState, bool outerAlone) {
    if (!started || libraryState <= 0 || libraryState > 3) return SQVFR_MULTI_VIEW_NONE;
    if (outerAlone) return SQVFR_MULTI_VIEW_EYES_ONLY;
    return libraryState == 1 ? SQVFR_MULTI_VIEW_NVIDIA
           : libraryState == 2 ? SQVFR_MULTI_VIEW_SOFTWARE
                               : SQVFR_MULTI_VIEW_FALLBACK;
}

const char* MultiViewName(int libraryState) {
    switch (libraryState) {
    case 1: return "MVR (NVIDIA)";
    case 2: return "MVR (instancing)";
    case 3: return "MVR stopped (see the log)";
    default: return "MVR off";
    }
}

std::vector<std::string> OldLogs(std::vector<std::string> names, size_t keep) {
    std::vector<std::string> logs;
    for (std::string& n : names)
        if (n.size() > 9 && n.rfind("qvfr_", 0) == 0 && n.compare(n.size() - 4, 4, ".log") == 0) logs.push_back(std::move(n));
    std::sort(logs.begin(), logs.end());
    const size_t old = logs.size() + 1 > keep ? logs.size() + 1 - keep : 0;
    logs.resize(old < logs.size() ? old : logs.size());
    return logs;
}

void StatusLines::Set(const char* key, std::string text) {
    if (text.size() > kStatusMax) text.resize(kStatusMax);
    std::lock_guard lock(m_);
    pending_[key] = std::move(text);
}

bool StatusLines::Flush() {
    static sqvfr::Status file;
    std::lock_guard flush(flushM_);
    std::map<std::string, std::string> lines;
    {
        std::lock_guard lock(m_);
        lines.swap(pending_);
    }
    bool wrote = false;
    for (auto& [key, text] : lines) {
        const auto it = written_.find(key);
        if (it != written_.end() && it->second == text) continue;
        if (file.set(key.c_str(), text)) {
            written_[key] = text;
            wrote = true;
        } else {
            std::lock_guard lock(m_);  // tried again at the next flush, unless a newer line came
            pending_.emplace(key, text);
        }
    }
    return wrote;
}

}  // namespace sqvfr_mod
