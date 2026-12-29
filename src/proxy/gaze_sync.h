// When the OpenXR layer calls xrSyncActions for the gaze (xr_layer.cpp).
//
// Some runtimes read the gaze at xrLocateSpace, others give the one of the last xrSyncActions. On the first kind (Pimax
// OpenXR) a sync takes time from the game's render thread for nothing, on the second (SteamVR) the focus area only
// follows the eyes with a sync in every frame. The layer finds out which one it runs on: it looks the gaze up for the
// same time right before and right after a sync. When the eyes moved since the previous sync, a gaze of the second kind
// jumps there. Every frame syncs until enough eye movements showed the first kind; from then on a sync a second does, and
// each of those is a check that goes back to every frame when the gaze jumps after all.
//
// Times in ms. No locks: the layer calls it under its own.
#pragma once

#include <algorithm>
#include <cmath>

namespace qvfr {

struct GazeLook {
    bool active = false;  // the gaze action is active
    bool ok = false;      // `dir` is valid
    double dir[3] = {};   // unit vector relative to the head
};

inline double DegreesBetween(const GazeLook& a, const GazeLook& b) {
    const double x = a.dir[0] - b.dir[0], y = a.dir[1] - b.dir[1], z = a.dir[2] - b.dir[2];
    return 2 * std::asin((std::min)(std::sqrt(x * x + y * y + z * z) / 2, 1.0)) * 57.29577951308232;
}

class GazeSync {
public:
    enum class Mode { Testing, EveryFrame, OnDemand };  // Testing syncs every frame too
    enum class Change { None, OnDemand, Latched, Unclear, Back };

    static constexpr double kEveryMs = 1000;        // OnDemand: at least this often
    static constexpr double kInactiveEveryMs = 100;  // OnDemand: while the action is inactive
    static constexpr double kMovedDeg = 1.0;        // the eyes moved since the last sync
    static constexpr double kMovementMs = 300;      // comparisons closer than this are one eye movement
    static constexpr int kMovements = 20;           // the verdict's least, at most a tenth of them with a jump
    static constexpr int kUnclearMovements = 200;   // no verdict by then, or after so many frames: every frame
    static constexpr int kTestFrames = 20000;
    static constexpr int kBackAt = 4;               // OnDemand: a jump counts 2 up, a movement without one 1 down

    Mode GetMode() const { return mode_; }
    int Movements() const { return movements_; }
    int Jumps() const { return jumps_; }
    double LastJumpDeg() const { return lastJump_; }

    // The session's state or the active sets changed: the next frame syncs.
    void Changed() { changed_ = true; }
    bool Pending() const { return changed_; }

    bool Due(double now) const {
        if (mode_ != Mode::OnDemand || changed_ || lastMs_ < 0) return true;
        return now - lastMs_ >= (active_ ? kEveryMs : kInactiveEveryMs);
    }
    // With Due: the gaze is also looked up before the sync.
    bool Compares() const { return mode_ != Mode::EveryFrame && !changed_ && last_.ok; }

    // A frame without a sync of the layer's: whether the action was active.
    void Skipped(bool active) { active_ = active; }

    // A sync by somebody else than the layer, without lookups round it.
    void SyncedElsewhere(double now) {
        lastMs_ = now;
        changed_ = false;
        last_ = GazeLook{};
    }

    // The layer synced. `focused`: with the session's focus; `before` null: not looked up before it.
    Change Synced(double now, bool focused, const GazeLook* before, const GazeLook& after) {
        Change change = Change::None;
        if (before && focused && last_.ok && after.ok) {
            if (mode_ == Mode::Testing) ++frames_;
            const double moved = DegreesBetween(after, last_);
            if (moved >= kMovedDeg) {
                const double jump = before->ok ? DegreesBetween(*before, after) : moved;
                change = Judge(now, jump > moved / 4, jump);
            }
            if (mode_ == Mode::Testing && frames_ >= kTestFrames) {
                mode_ = Mode::EveryFrame;
                change = Change::Unclear;
            }
        }
        lastMs_ = now;
        changed_ = false;
        active_ = after.active;
        last_ = focused ? after : GazeLook{};
        return change;
    }

private:
    Mode mode_ = Mode::Testing;
    bool changed_ = false, active_ = false;
    double lastMs_ = -1, movementMs_ = -1e9;
    GazeLook last_;  // right after the last sync
    int frames_ = 0, movements_ = 0, jumps_ = 0, against_ = 0;
    double lastJump_ = 0;

    Change Judge(double now, bool jumped, double jump) {
        if (jumped) lastJump_ = jump;
        if (mode_ == Mode::OnDemand) {
            against_ = jumped ? against_ + 2 : (std::max)(against_ - 1, 0);
            if (against_ < kBackAt) return Change::None;
            mode_ = Mode::EveryFrame;
            return Change::Back;
        }
        if (now - movementMs_ < kMovementMs) return Change::None;
        movementMs_ = now;
        ++movements_;
        jumps_ += jumped;
        if (movements_ < kMovements) return Change::None;
        if (jumps_ * 10 <= movements_) {
            mode_ = Mode::OnDemand;
            return Change::OnDemand;
        }
        if (jumps_ * 2 < movements_ && movements_ < kUnclearMovements) return Change::None;
        mode_ = Mode::EveryFrame;
        return jumps_ * 2 >= movements_ ? Change::Latched : Change::Unclear;
    }
};

}  // namespace qvfr
