#pragma once

#include <algorithm>
#include <cmath>
#include <cstring>

namespace qvfr::hud {

// [fps_hud]: the performance overlay. details: the full overlay (GPU and CPU columns), otherwise the minimal one (the
// frame rate and the GPU and CPU frame times). Head locked at one of four places or at angles of its own; gaze_fade
// (off by default): with eye tracking it fades to kFadedOpacity while the gaze is off it.
inline constexpr float kDistanceM = 0.49f;  // from the eyes, the default
inline constexpr float kMinDistanceM = 0.3f, kMaxDistanceM = 1.5f;
inline constexpr float kMaxHorizontalDeg = 40, kMaxVerticalDeg = 33;  // of a custom place, to its centre
inline constexpr float kFadedOpacity = 0.1f;
enum Position { Bottom, Top, Left, Right, Custom, kPositions };
inline const char* const kPositionNames[kPositions] = {"bottom", "top", "left", "right", "custom"};

struct Settings {
    bool enabled = false, details = true, hotkey = true, gazeFade = false;
    int modifier = 0xA3, key = 0x72;  // right Ctrl + F3
    int position = Bottom;
    float horizontalDeg = 0, verticalDeg = -18;  // position=custom: the centre, right and up from straight ahead
    float distanceM = kDistanceM;                // the size in the view stays the same
    float scale = 1;
    bool operator==(const Settings&) const = default;
};

inline int PositionOf(const char* name) {
    for (int i = 0; i < kPositions; ++i)
        if (!_stricmp(name, kPositionNames[i])) return i;
    return Bottom;
}

inline float Bounded(float v, float fallback, float lo, float hi) {
    return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback;
}
inline Settings Sanitize(Settings s) {
    s.scale = Bounded(s.scale, 1, 0.5f, 2);
    s.horizontalDeg = Bounded(s.horizontalDeg, 0, -kMaxHorizontalDeg, kMaxHorizontalDeg);
    s.verticalDeg = Bounded(s.verticalDeg, -18, -kMaxVerticalDeg, kMaxVerticalDeg);
    s.distanceM = Bounded(s.distanceM, kDistanceM, kMinDistanceM, kMaxDistanceM);
    if (s.position < 0 || s.position >= kPositions) s.position = Bottom;
    if (s.modifier < 0 || s.modifier > 0xFE) s.modifier = 0;
    if (s.key < 0 || s.key > 0xFE) s.key = 0;
    return s;
}

// The overlay's place relative to the eyes (x right, y up, -z forward, metres): its centre and its rotation as a
// matrix (rows) and a quaternion (x, y, z, w).
struct Pose {
    float pos[3];
    float rot[3][3];
    float quat[4];
};
// At the angles from straight ahead (positive right and up), facing the eyes, its top leaning away by tilt (negative:
// towards the eyes).
inline Pose PoseAt(float xDegrees, float yDegrees, float tiltDegrees, float distanceM = kDistanceM) {
    constexpr double rad = 3.14159265358979323846 / 180;
    const double a = xDegrees * rad, e = yDegrees * rad;
    const double yaw = -a, pitch = e - tiltDegrees * rad;
    const double cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
    Pose p{};
    p.pos[0] = (float)(distanceM * std::sin(a) * std::cos(e));
    p.pos[1] = (float)(distanceM * std::sin(e));
    p.pos[2] = (float)(-distanceM * std::cos(a) * std::cos(e));
    const double r[3][3] = {{cy, sy * sp, sy * cp}, {0, cp, -sp}, {-sy, cy * sp, cy * cp}};  // Ry(yaw) * Rx(pitch)
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) p.rot[i][j] = (float)r[i][j];
    const double cy2 = std::cos(yaw / 2), sy2 = std::sin(yaw / 2), cp2 = std::cos(pitch / 2), sp2 = std::sin(pitch / 2);
    p.quat[0] = (float)(cy2 * sp2);
    p.quat[1] = (float)(sy2 * cp2);
    p.quat[2] = (float)(-sy2 * sp2);
    p.quat[3] = (float)(cy2 * cp2);
    return p;
}
// The centre in the view, degrees right and up from straight ahead. Bottom is 6 degrees above fpsVR's head-locked
// overlay (0.45 m ahead, 0.20 m down, face 15 degrees up: PoseAt(0, -24, -9)); top is a little closer to the centre;
// left and right sit a little below the line of sight.
struct Angles {
    float right, up;
};
inline constexpr Angles kPlaces[Custom] = {{0, -18}, {0, 16}, {-22, -6}, {22, -6}};
inline Angles AnglesOf(const Settings& s) {
    if (s.position >= 0 && s.position < Custom) return kPlaces[s.position];
    return {s.horizontalDeg, s.verticalDeg};
}
// Its lean by height: facing the eyes near the line of sight, up to 9 degrees towards them from bottom down (fpsVR's)
// and away from them from top up.
inline float TiltAt(float up) {
    return up < -6 ? (std::max)((up + 6) * 0.75f, -9.0f) : up > 0 ? (std::min)(up * 9 / 16, 9.0f) : 0.0f;
}
inline Pose PoseOf(const Settings& s) {
    const Angles a = AnglesOf(s);
    return PoseAt(a.right, a.up, TiltAt(a.up), s.distanceM);
}

}  // namespace qvfr::hud
