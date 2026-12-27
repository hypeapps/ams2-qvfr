// The gaze lookup of a frame on a thread of its own (xr_layer.cpp), for runtimes where it takes a noticeable part of a
// millisecond (Pimax OpenXR: 0.1 ms).
//
// The game's render thread hands the lookup over after its last OpenXR call before the eye groups (the right eye's
// GetEyeToHeadTransform; earlier, the runtime's lock would hold one of the two up) and picks the gaze up where the frame
// first needs it, when the first eye group begins, about half a millisecond later. It never waits: a frame whose lookup is
// not ready keeps the gaze of the frame before.
#pragma once

#include <openxr/openxr.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>

#include "gaze_sync.h"

namespace qvfr {

// The unit vector a pose looks along: (0, 0, -1) rotated by its orientation.
bool Forward(const XrQuaternionf& q, double d[3]);

class GazeThread {
public:
    struct Job {
        uint64_t frame = 0;
        XrSession session = XR_NULL_HANDLE;
        XrAction action = XR_NULL_HANDLE;
        XrSpace gaze = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
        XrTime time = 0;
        PFN_xrGetActionStatePose state = nullptr;
        PFN_xrLocateSpace locate = nullptr;
    };
    struct Result {
        uint64_t frame = 0;
        GazeLook look;
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        double ms = 0, doneMs = 0;  // the lookup's time, when it was done (NowMs)
    };

    // False: no thread (the system gave none).
    bool Start(const Job& job);
    // The lookup of `frame`, once, when it is done.
    bool Take(uint64_t frame, Result& out);
    // From here on no lookup runs and none is left: before the session and its spaces go.
    void Quiet();
    // Quiet, and the thread ends. The next Start makes a new one.
    void Stop();

private:
    void Run();

    // Not a member: a thread still there at the process's end must not take it down.
    std::thread* thread_ = nullptr;
    std::atomic<uint32_t> ticket_{0};
    std::atomic<bool> stop_{false};
    std::mutex running_;  // held through the runtime's calls; taken before m_
    std::mutex m_;        // the job and the result
    bool pending_ = false;
    Job job_;
    Result result_;
};

// The places of a frame the thread needs. A frame may only leave its lookup to the thread when the one before went by
// both, in order: a menu has no eye groups, and a frame that never picks its gaze up would keep the old one.
class LatePlaces {
    bool eyes_ = false, groups_ = false;
    bool planned_ = false, started_ = false, taken_ = false;

public:
    // The frame's start: whether its lookup goes to the thread.
    bool Plan(bool wanted) {
        planned_ = wanted && groups_;
        eyes_ = groups_ = started_ = taken_ = false;
        return planned_;
    }
    // The eyes' transforms were asked: whether to hand the lookup over now.
    bool Eyes() {
        eyes_ = true;
        const bool start = planned_ && !started_;
        started_ |= start;
        return start;
    }
    // The first eye group begins: whether to pick the lookup up now.
    bool Groups() {
        groups_ = eyes_;
        const bool take = started_ && !taken_;
        taken_ |= take;
        return take;
    }
};

}  // namespace qvfr
