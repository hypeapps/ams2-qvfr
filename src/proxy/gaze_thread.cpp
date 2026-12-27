#include "gaze_thread.h"

#include <windows.h>

#include <cmath>
#include <system_error>

#include "common.h"

namespace qvfr {

bool Forward(const XrQuaternionf& q, double d[3]) {
    // v' = v + 2 q.xyz x (q.xyz x v + w v)
    const double v[3] = {0, 0, -1};
    const double t[3] = {q.y * v[2] - q.z * v[1] + q.w * v[0], q.z * v[0] - q.x * v[2] + q.w * v[1],
                         q.x * v[1] - q.y * v[0] + q.w * v[2]};
    d[0] = v[0] + 2 * (q.y * t[2] - q.z * t[1]);
    d[1] = v[1] + 2 * (q.z * t[0] - q.x * t[2]);
    d[2] = v[2] + 2 * (q.x * t[1] - q.y * t[0]);
    const double len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (len <= 1e-6) return false;
    for (int i = 0; i < 3; ++i) d[i] /= len;
    return true;
}

bool GazeThread::Start(const Job& job) {
    if (!thread_) {
        stop_ = false;
        try {
            thread_ = new std::thread([this] { Run(); });
        } catch (const std::system_error&) {
            return false;
        }
    }
    {
        std::lock_guard lock(m_);
        job_ = job;
        pending_ = true;
    }
    ++ticket_;
    ticket_.notify_one();
    return true;
}

bool GazeThread::Take(uint64_t frame, Result& out) {
    std::lock_guard lock(m_);
    if (!frame || result_.frame != frame) return false;
    out = result_;
    result_.frame = 0;
    return true;
}

void GazeThread::Quiet() {
    std::lock_guard running(running_);
    std::lock_guard lock(m_);
    pending_ = false;
    result_ = Result{};
}

void GazeThread::Stop() {
    Quiet();
    if (!thread_) return;
    stop_ = true;
    ++ticket_;
    ticket_.notify_one();
    thread_->join();
    delete thread_;
    thread_ = nullptr;
}

void GazeThread::Run() {
    // It works for a tenth of a millisecond a frame and the frame wants the result soon: before the game's workers.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    uint32_t seen = ticket_.load();
    while (!stop_) {
        Guarded("gaze thread", [&] {
            std::lock_guard running(running_);
            Job job;
            {
                std::lock_guard lock(m_);
                if (!pending_) return;
                job = job_;
                pending_ = false;
            }
            Result r;
            const double t = NowMs();
            XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
            gi.action = job.action;
            XrActionStatePose st{XR_TYPE_ACTION_STATE_POSE};
            r.look.active = XR_SUCCEEDED(job.state(job.session, &gi, &st)) && st.isActive;
            r.look.ok = r.look.active && XR_SUCCEEDED(job.locate(job.gaze, job.view, job.time, &r.loc)) &&
                        (r.loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
                        Forward(r.loc.pose.orientation, r.look.dir);
            r.doneMs = NowMs();
            r.ms = r.doneMs - t;
            r.frame = job.frame;
            std::lock_guard lock(m_);
            result_ = r;
        });
        ticket_.wait(seen);
        seen = ticket_.load();
    }
}

}  // namespace qvfr
