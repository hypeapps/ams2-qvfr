#include "settings.h"

#include <array>
#include <cstdio>
#include <iterator>

namespace sqvfr_mod {

namespace {

struct Option {
    const char* value;
    int number;
    const char* name;
};

constexpr Option kUpscalers[] = {{"dlss", 0, "NVIDIA DLSS"}, {"fsr", 1, "AMD FSR"}};
constexpr Option kFocusModes[] = {{"100", 100, "DLAA"},     {"77", 77, "Ultra quality"}, {"67", 67, "Quality"},
                                  {"58", 58, "Balanced"},   {"50", 50, "Performance"}};
constexpr Option kFocusPresets[] = {{"default", 0, "default"}, {"k", 11, "K"}, {"m", 13, "M"}};
constexpr Option kPeripheryPresets[] = {{"k", 11, "K"}, {"f", 6, "F"}};
constexpr Option kFsrVersions[] = {{"auto", 0, "FSR 4 where available"}, {"3", 3, "FSR 3.1"}};

template <size_t N>
int Pick(const std::function<bool(const char*, std::string&)>& get, const char* key, const Option (&options)[N],
         int def) {
    std::string v;
    if (!get(key, v)) return def;
    for (const Option& o : options)
        if (v == o.value) return o.number;
    return def;
}

template <size_t N>
const char* Name(const Option (&options)[N], int number) {
    for (const Option& o : options)
        if (o.number == number) return o.name;
    return "?";
}

bool Toggle(const std::function<bool(const char*, std::string&)>& get, const char* key, bool def) {
    std::string v;
    if (!get(key, v)) return def;
    return v == "1" ? true : v == "0" ? false : def;
}

std::string FocusMode(int percent) {
    char b[48];
    std::snprintf(b, sizeof b, "%s (%d%%)", Name(kFocusModes, percent), percent);
    return b;
}

}  // namespace

Upscaling ReadUpscaling(const std::function<bool(const char*, std::string&)>& get) {
    const Upscaling d;
    Upscaling u;
    u.on = Toggle(get, "upscaling", d.on);
    u.upscaler = Pick(get, "upscaler", kUpscalers, d.upscaler);
    u.focusPercent = Pick(get, "focus_mode", kFocusModes, d.focusPercent);
    u.focusPreset = Pick(get, "focus_preset", kFocusPresets, d.focusPreset);
    u.peripheryPreset = Pick(get, "periphery_preset", kPeripheryPresets, d.peripheryPreset);
    u.fsrVersion = Pick(get, "fsr_version", kFsrVersions, d.fsrVersion);
    u.dlss5 = Toggle(get, "dlss5", d.dlss5);
    return u;
}

std::string DescribeUpscaling(const Upscaling& u) {
    if (!u.on) return "off";
    std::string s = std::string("on: ") + Name(kUpscalers, u.upscaler);
    if (u.upscaler == 1) {
        s += std::string(" (") + Name(kFsrVersions, u.fsrVersion) + "), periphery DLAA, focus " + FocusMode(u.focusPercent);
        return s;
    }
    s += std::string(", periphery DLAA preset ") + Name(kPeripheryPresets, u.peripheryPreset) + ", focus " +
         FocusMode(u.focusPercent) + " preset " + Name(kFocusPresets, u.focusPreset);
    if (u.dlss5) s += ", DLSS5 on";
    return s;
}

std::string UpscalingChanges(const Upscaling& was, const Upscaling& now) {
    std::string s;
    auto add = [&s](const std::string& part) { s += (s.empty() ? "" : ", ") + part; };
    constexpr const char* kNextStart = " (applies at the game's next start)";
    if (now.on != was.on) add(std::string("upscaling ") + (now.on ? "on" : "off (the game's TAA)"));
    if (now.upscaler != was.upscaler) add(std::string("upscaler ") + Name(kUpscalers, now.upscaler));
    if (now.focusPercent != was.focusPercent) add("focus mode " + FocusMode(now.focusPercent));
    if (now.focusPreset != was.focusPreset) add(std::string("focus preset ") + Name(kFocusPresets, now.focusPreset));
    if (now.peripheryPreset != was.peripheryPreset)
        add(std::string("periphery preset ") + Name(kPeripheryPresets, now.peripheryPreset));
    if (now.fsrVersion != was.fsrVersion) add(std::string("FSR version ") + Name(kFsrVersions, now.fsrVersion) + kNextStart);
    if (now.dlss5 != was.dlss5) add(std::string("DLSS5 ") + (now.dlss5 ? "on" : "off"));
    return s;
}

Rendering ReadRendering(const std::function<bool(const char*, std::string&)>& get) {
    const Rendering d;
    Rendering r;
    r.mvr = Toggle(get, "mvr", d.mvr);
    r.mvrInstancing = Toggle(get, "mvr_instancing", d.mvrInstancing);
    r.focusCull = Toggle(get, "focus_cull", d.focusCull);
    r.sunEffects = Toggle(get, "sun_effects", d.sunEffects);
    r.bonnetFromOuter = Toggle(get, "bonnet_from_outer", d.bonnetFromOuter);
    r.bonnetOneImage = Toggle(get, "bonnet_one_image", d.bonnetOneImage);
    r.liveTrackFix = Toggle(get, "live_track_fix", d.liveTrackFix);
    r.taaViews = Toggle(get, "taa_views", d.taaViews);
    r.taaMotionFix = Toggle(get, "taa_motion_fix", d.taaMotionFix);
    r.gpuSpans = Toggle(get, "gpu_spans", d.gpuSpans);
    std::string v;
    if (get("mvr_four_views", v) && v.size() == 1 && v[0] >= '0' && v[0] <= '4') r.fourViews = v[0] - '0';
    return r;
}

std::string RenderingChanged(const Rendering& r) {
    const Rendering d;
    const auto values = [](const Rendering& v) {
        return std::array<int, std::size(kRenderingKeys)>{v.mvr,            v.mvrInstancing, v.focusCull, v.sunEffects,
                                                          v.bonnetFromOuter, v.bonnetOneImage, v.liveTrackFix, v.taaViews,
                                                          v.taaMotionFix,    v.gpuSpans,       v.fourViews};
    };
    const auto now = values(r), def = values(d);
    std::string s;
    for (size_t i = 0; i < std::size(now); ++i)
        if (now[i] != def[i])
            s += (s.empty() ? "" : ", ") + std::string(kRenderingKeys[i]) + "=" + std::to_string(now[i]);
    return s;
}

}  // namespace sqvfr_mod
