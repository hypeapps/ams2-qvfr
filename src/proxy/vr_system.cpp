#include "vr_system.h"

#include <cmath>
#include <string>

#include "common.h"
#include "diag.h"

namespace qvfr::vrsystem {

namespace {

bool Near(float a, float b) { return std::fabs(a - b) <= 1e-3f; }

}  // namespace

bool ReadViews(vr::IVRSystem* real, const char* who, focus::Views& v) {
    v = focus::Views{};
    if (!real) return false;
    real->GetRecommendedRenderTargetSize(&v.gridW, &v.gridH);
    if (v.gridW < 64 || v.gridH < 64) return true;
    for (int i = 0; i < 2; ++i) {
        const vr::EVREye ev = i ? vr::Eye_Right : vr::Eye_Left;
        focus::Frustum& e = v.eye[i];
        real->GetProjectionRaw(ev, &e.l, &e.r, &e.t, &e.b);
        if (!(e.r > e.l) || !(e.b > e.t)) return true;
        // The game uses GetProjectionMatrix; a replacement only works if it matches the formula.
        vr::HmdMatrix44_t m = real->GetProjectionMatrix(ev, 0.1f, 100.0f, vr::API_DirectX);
        float m00 = 2 / (e.r - e.l), m02 = (e.r + e.l) / (e.r - e.l), m11 = 2 / (e.b - e.t), m12 = (e.b + e.t) / (e.b - e.t);
        if (!Near(m.m[0][0], m00) || !Near(m.m[0][2], m02) || !Near(m.m[1][1], m11) || !Near(m.m[1][2], m12)) {
            Log("%s: GetProjectionMatrix (%s eye) does not match GetProjectionRaw: matrix %.5f %.5f %.5f %.5f, "
                "formula %.5f %.5f %.5f %.5f",
                who, i ? "right" : "left", m.m[0][0], m.m[0][2], m.m[1][1], m.m[1][2], m00, m02, m11, m12);
            return false;
        }
    }
    return true;
}

void NoteHeadset(vr::IVRSystem* real) {
    if (!real) return;
    auto prop = [&](vr::ETrackedDeviceProperty p) {
        char buf[256] = {};
        vr::TrackedPropertyError e = vr::TrackedProp_Success;
        real->GetStringTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, p, buf, sizeof(buf), &e);
        return e == vr::TrackedProp_Success ? std::string(buf) : std::string("?");
    };
    // Prop_TrackingSystemName_String is whatever the driver reports: CustomHeadsetOpenVR keeps Pimax's "aapvr" for
    // Pimax headsets. Prop_ActualTrackingSystemName_String (1054, not in the 0.9.12 header) is set by SteamVR to the
    // name of the driver that is loaded; older runtimes do not have it.
    constexpr auto kActualTrackingSystemName = (vr::ETrackedDeviceProperty)1054;
    const std::string trackingSystem = prop(vr::Prop_TrackingSystemName_String);
    const std::string actual = prop(kActualTrackingSystemName);
    const std::string driver = actual != "?" && !actual.empty() ? actual : trackingSystem;
    std::string driverNote = "SteamVR driver \"" + driver + "\"";
    if (driver != trackingSystem) driverNote += ", tracking system \"" + trackingSystem + "\"";
    diag::Set("Headset", "\"" + prop(vr::Prop_ModelNumber_String) + "\" by \"" + prop(vr::Prop_ManufacturerName_String) +
                       "\" (" + driverNote + ")");

    // Pimax's own SteamVR driver gives a wrong gaze to OpenVR apps: GetEyeTrackedFoveationCenter lands far outside the
    // image (its gaze origin is not head-relative and its forward is +Z; checked 2026-11-03, Dream Air). Its OpenXR gaze
    // is usable. Not for headsets that say they have no eye tracking (Prop_SupportsXrEyeGazeInteraction_Bool, 2.x id).
    const Config& c = Cfg();
    if (driver == "aapvr" && c.quadMode == QuadMode::Quad && c.followGaze && c.gazeRead) {
        constexpr auto kSupportsXrEyeGaze = (vr::ETrackedDeviceProperty)6009;
        vr::TrackedPropertyError e = vr::TrackedProp_Success;
        const bool eye = real->GetBoolTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, kSupportsXrEyeGaze, &e);
        if (eye || e != vr::TrackedProp_Success)
            diag::Report(diag::Level::Serious, "pimax-openvr-gaze",
                   "Eye tracking does not work with Pimax's SteamVR driver on the OpenVR path: it gives the game a wrong "
                   "gaze, so the sharp area does not follow your eyes. Set the VR API to OpenXR in the mod's settings "
                   "(path=openxr in [runtime]) or use the CustomHeadsetOpenVR driver. To drop eye tracking instead, turn "
                   "it off in the settings (follow_gaze=0).");
    }
}

}  // namespace qvfr::vrsystem
