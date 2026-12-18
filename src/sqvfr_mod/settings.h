// The mod's Upscaling card (settings.json) as the render library's settings, plain mapping without the host (tested by
// qvfr_sqvfr_mod_test).
#pragma once

#include <functional>
#include <string>

namespace sqvfr_mod {

// The card's values in the render library's terms (qvfr::Config). The periphery is always DLAA.
struct Upscaling {
    bool on = false;          // dlaa; applies at the game's next start
    int upscaler = 0;         // dlaaUpscaler: 0 NVIDIA DLSS, 1 AMD FSR
    int focusPercent = 100;   // dlaaFocusRenderScale x 100: 100 DLAA, 77, 67, 58, 50
    int focusPreset = 0;      // dlaaFocusPreset: 0 NVIDIA's choice, 11 K, 13 M
    int peripheryPreset = 11; // dlaaOuterPreset: 11 K, 6 F
    int fsrVersion = 0;       // dlaaFsrVersion: 0 the newest, 3 FSR 3.1; applies at the game's next start
    bool dlss5 = false;       // nrMode 2 (final)

    bool operator==(const Upscaling&) const = default;
};

// The keys the mod reads, in settings.json's order. dlss5 isn't on the card: only [mod_ams2-qvfr] dlss5=1 in
// sim-qvfr.ini turns it on.
constexpr const char* kUpscalingKeys[] = {"upscaling", "upscaler", "focus_mode", "focus_preset", "periphery_preset",
                                          "fsr_version", "dlss5"};
constexpr const char* kOffCardKey = "dlss5";

// `get(key, value)`: the setting's stored text, false when not set. A value not in settings.json's options reads as the
// default.
Upscaling ReadUpscaling(const std::function<bool(const char* key, std::string& value)>& get);

// For the core's log: "on: NVIDIA DLSS, periphery DLAA preset K, focus Quality (67%) preset default" or "off".
std::string DescribeUpscaling(const Upscaling& u);
// What changed from `was` to `now`, "focus mode Quality (67%), periphery preset F"; with " (applies at the game's next
// start)" after the FSR version. Empty when nothing did.
std::string UpscalingChanges(const Upscaling& was, const Upscaling& now);

}  // namespace sqvfr_mod
