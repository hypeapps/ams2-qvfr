// The mod's cards (settings.json) and its keys off the cards as the render library's settings, plain mapping without the
// host (tested by qvfr_sqvfr_mod_test).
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

// The Rendering card's MVR and the keys off the cards for diagnosing the effects ([mod_ams2-qvfr] only, named as
// qvfr.ini's [mvr] and [debug] keys of the standalone release). Read once at the start: they apply at the game's next
// start.
struct Rendering {
    bool mvr = true;             // mvr (the card): the focus views drawn in the periphery's passes
    bool mvrInstancing = false;  // mvr_instancing: by instancing on NVIDIA cards too (testers)
    bool focusCull = true;       // focus_cull
    bool sunEffects = true;      // sun_effects
    bool bonnetFromOuter = true; // bonnet_from_outer
    bool bonnetOneImage = true;  // bonnet_one_image
    bool liveTrackFix = true;    // live_track_fix
    bool taaViews = true;        // taa_views
    bool taaMotionFix = true;    // taa_motion_fix
    bool gpuSpans = false;       // gpu_spans: GPU times of every view and pass in the log, not only the frame's
    int fourViews = 3;           // mvr_four_views: 0 to 4 as in qvfr.ini; 3 draws the scene once for all four views, 0 once per eye

    bool operator==(const Rendering&) const = default;
};

// The keys, the card's first.
constexpr const char* kRenderingKeys[] = {"mvr",          "mvr_instancing",    "focus_cull",
                                          "sun_effects",  "bonnet_from_outer", "bonnet_one_image",
                                          "live_track_fix", "taa_views",       "taa_motion_fix",
                                          "gpu_spans",    "mvr_four_views"};
constexpr size_t kRenderingCardKeys = 1;

// `get` as for ReadUpscaling; a value other than "1" or "0" (mvr_four_views: "0" to "4") reads as the default.
Rendering ReadRendering(const std::function<bool(const char* key, std::string& value)>& get);
// The keys whose value isn't the default, "focus_cull=0, sun_effects=0"; empty when none.
std::string RenderingChanged(const Rendering& r);

}  // namespace sqvfr_mod
