#pragma once

#include <algorithm>
#include <cmath>
#include <cstring>

namespace qvfr::hud {

// [fps_hud]: the performance overlay. details: the full overlay (GPU and CPU columns), otherwise the minimal one (the
// frame rate and the GPU and CPU frame times). Head locked at one of four places, kDistanceM from the eyes; gaze_fade
// (off by default): with eye tracking it fades to kFadedOpacity while the gaze is off it.
inline constexpr float kDistanceM = 0.49f;
inline constexpr float kFadedOpacity = 0.1f;
enum Position { Bottom, Top, Left, Right, kPositions };
inline const char* const kPositionNames[kPositions] = {"bottom", "top", "left", "right"};

struct Settings {
    bool enabled = false, details = true, hotkey = true, gazeFade = false;
    int modifier = 0xA3, key = 0x72;  // right Ctrl + F3
    int position = Bottom;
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
inline Pose PoseAt(float xDegrees, float yDegrees, float tiltDegrees) {
    constexpr double rad = 3.14159265358979323846 / 180;
    const double a = xDegrees * rad, e = yDegrees * rad;
    const double yaw = -a, pitch = e - tiltDegrees * rad;
    const double cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
    Pose p{};
    p.pos[0] = (float)(kDistanceM * std::sin(a) * std::cos(e));
    p.pos[1] = (float)(kDistanceM * std::sin(e));
    p.pos[2] = (float)(-kDistanceM * std::cos(a) * std::cos(e));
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
// Bottom is 6 degrees above fpsVR's head-locked overlay (0.45 m ahead, 0.20 m down, face 15 degrees up: PoseAt(0, -24,
// -9)), with its lean; top is a little closer to the centre and leans the other way; left and right sit a little below
// the line of sight, facing the eyes.
inline Pose PoseOf(const Settings& s) {
    switch (s.position) {
        case Top: return PoseAt(0, 16, 9);
        case Left: return PoseAt(-22, -6, 0);
        case Right: return PoseAt(22, -6, 0);
        default: return PoseAt(0, -18, -9);
    }
}

}  // namespace qvfr::hud
