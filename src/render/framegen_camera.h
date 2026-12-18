// Camera jumps for the frame generation inputs: another camera, a teleport, a frame so long that its vectors are of no
// use. The camera is followed from frame to frame; a jump is a step or a turn no driving and no head makes in one frame.
#pragma once

#include <algorithm>
#include <cmath>

namespace qvfr::fginputs {

struct Camera {
    bool known = false;
    double pos[3] = {};  // metres
    double rot[9] = {};  // a rotation matrix, the same convention in every frame
};

class CameraTrack {
public:
    static constexpr double kAside = 0.75;    // metres from where the last step leads
    static constexpr double kFar = 12.0;      // metres in one frame
    static constexpr double kTurnDeg = 35.0;  // in one frame

    double step = 0, aside = 0, turn = 0;  // of the last Next

    // This frame's camera; true: it jumped since the last frame. An unknown camera never jumps.
    bool Next(const Camera& now) {
        step = aside = turn = 0;
        bool jump = false;
        if (now.known && last_.known) {
            double trace = 0;
            for (int i = 0; i < 9; ++i) trace += now.rot[i] * last_.rot[i];
            turn = std::acos(std::clamp((trace - 1) / 2, -1.0, 1.0)) * 57.29577951;
            step = Dist(now.pos, last_.pos);
            // Frames differ in length: up to four of the last step count as on its way. Right after a jump there is no
            // last step, and a fast car's own one must not look like the next jump.
            if (before_.known) {
                double d[3], dd = 0, dot = 0;
                for (int i = 0; i < 3; ++i) {
                    d[i] = last_.pos[i] - before_.pos[i];
                    dd += d[i] * d[i];
                    dot += d[i] * (now.pos[i] - last_.pos[i]);
                }
                const double k = dd > 1e-12 ? std::clamp(dot / dd, 0.0, 4.0) : 0;
                const double at[3] = {last_.pos[0] + k * d[0], last_.pos[1] + k * d[1], last_.pos[2] + k * d[2]};
                aside = Dist(now.pos, at);
            }
            jump = turn > kTurnDeg || step > kFar || aside > kAside;
        }
        before_ = jump ? Camera{} : last_;
        last_ = now;
        return jump;
    }
    void Reset() { last_ = before_ = Camera{}; }

private:
    static double Dist(const double* a, const double* b) {
        return std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
    }
    Camera last_, before_;
};

}  // namespace qvfr::fginputs
