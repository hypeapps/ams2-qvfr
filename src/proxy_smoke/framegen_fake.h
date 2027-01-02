// A fake OpenXR runtime's frame loop in real time, for the frame generation tests (framegen_picture_smoke.cpp, xr_smoke.cpp):
// it keeps OpenXR's rules and counts every call out of order. xrWaitFrame holds until the next slot's wake-up and until
// the frame before is begun; a late caller gets the next slot it can still make. Like Virtual Desktop's runtime it hands the
// frames over on a thread of its own, from the first xrWaitFrame on: see Busy.
#pragma once

#include <windows.h>

#include <openxr/openxr.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Sleep() rounds up to 15.6 ms in a process without a window: the last part is a spin.
inline void HoldUntil(std::chrono::steady_clock::time_point until) {
    while (until - std::chrono::steady_clock::now() > std::chrono::milliseconds(17)) Sleep(1);
    while (std::chrono::steady_clock::now() < until) SwitchToThread();
}
inline void Work(int ms) { HoldUntil(std::chrono::steady_clock::now() + std::chrono::milliseconds(ms)); }

class FakeFrames {
public:
    static constexpr int64_t kPeriod = 10'000'000;  // 100 Hz
    explicit FakeFrames(int64_t period = kPeriod) : period_(period) {}
    struct Shown {
        XrTime time = 0;
        uint32_t layers = 0;
        XrSwapchain eye = XR_NULL_HANDLE, quad = XR_NULL_HANDLE;
        float posX = 0, fovLeft = 0, quadX = 0;
    };

    std::string order;         // W, B, E: the calls as they returned
    std::vector<Shown> shown;  // the frames taken
    int violations = 0, discarded = 0;
    bool hang = false;          // xrWaitFrame does not return
    DWORD lastWaitThread = 0;

    XrResult Wait(XrFrameState* st) {
        std::unique_lock lock(m_);
        if (inFlight_++) ++violations;  // two waits at once
        lastWaitThread = GetCurrentThreadId();
        const bool early = begun_ || !std::exchange(looping_, true);
        if (early && !begun_) busyUntil_ = Clock::time_point::max();
        cv_.wait(lock, [&] { return !waited_ && !hang; });
        int64_t j = lastSlot_ + 1;
        while (Now() > j * period_ + period_ / 2) ++j;
        lastSlot_ = j;
        lock.unlock();
        HoldUntil(start_ + std::chrono::nanoseconds(j * period_));
        lock.lock();
        waited_ = true;
        --inFlight_;
        if (!early) busyUntil_ = Clock::now() + std::chrono::milliseconds(2);
        order += 'W';
        st->predictedDisplayTime = (j + 2) * period_;
        st->predictedDisplayPeriod = period_;
        st->shouldRender = XR_TRUE;
        return XR_SUCCESS;
    }
    XrResult Begin() {
        std::lock_guard lock(m_);
        if (!waited_) {
            ++violations;
            return XR_ERROR_CALL_ORDER_INVALID;
        }
        waited_ = false;
        cv_.notify_all();
        order += 'B';
        if (begun_) {
            ++discarded;
            return XR_FRAME_DISCARDED;
        }
        begun_ = true;
        return XR_SUCCESS;
    }
    XrResult End(const XrFrameEndInfo* info) {
        std::lock_guard lock(m_);
        if (!begun_) {
            ++violations;
            return XR_ERROR_CALL_ORDER_INVALID;
        }
        begun_ = false;
        busyUntil_ = Clock::time_point::max();
        Shown s;
        s.time = info->displayTime;
        s.layers = info->layerCount;
        for (uint32_t i = 0; i < info->layerCount; ++i) {
            if (info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                auto p = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i]);
                s.eye = p->views[0].subImage.swapchain;
                s.posX = p->views[0].pose.position.x;
                s.fovLeft = p->views[0].fov.angleLeft;
            } else if (info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
                auto q = reinterpret_cast<const XrCompositionLayerQuad*>(info->layers[i]);
                s.quad = q->subImage.swapchain;
                s.quadX = q->pose.position.x;
            }
        }
        order += 'E';
        shown.push_back(s);
        return XR_SUCCESS;
    }
    // xrEndSession or xrDestroySession: no wait may be in the runtime; the frame order starts over.
    void EndSession() {
        std::lock_guard lock(m_);
        if (inFlight_) ++violations;
        waited_ = begun_ = looping_ = false;
        busyUntil_ = {};
    }
    // The runtime's thread takes the last frame or waits to begin the next one, or a call of the application's waits: a
    // swapchain made now would block both. Only an xrWaitFrame called after the last xrEndFrame waits for the thread, up
    // to 2 ms before it is done; the session's first does not.
    bool Busy() {
        std::lock_guard lock(m_);
        return inFlight_ > 0 || Clock::now() < busyUntil_;
    }
    void Release() {  // the end of `hang`
        std::lock_guard lock(m_);
        hang = false;
        cv_.notify_all();
    }
    // The frames that show the pose of the frame before them, and whether they are that frame in full, later.
    int Repeats(bool& same) const {
        int n = 0;
        same = true;
        for (size_t i = 1; i < shown.size(); ++i) {
            const Shown &a = shown[i - 1], &b = shown[i];
            same &= b.time > a.time;
            if (b.posX != a.posX) continue;
            ++n;
            same &= b.fovLeft == a.fovLeft && b.quadX == a.quadX && b.eye == a.eye && b.quad == a.quad &&
                    b.layers == a.layers;
        }
        return n;
    }

private:
    using Clock = std::chrono::steady_clock;
    int64_t Now() const {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start_).count();
    }
    const int64_t period_;
    const std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
    std::mutex m_;
    std::condition_variable cv_;
    int64_t lastSlot_ = 0;
    int inFlight_ = 0;
    bool waited_ = false, begun_ = false;
    bool looping_ = false;  // in this session: an xrWaitFrame
    Clock::time_point busyUntil_{};
};

// The "application": OpenComposite's frame. It rewrites its layer structures in place for every frame.
struct FakeGame {
    XrCompositionLayerProjectionView views[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                 {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const XrCompositionLayerBaseHeader* layers[2] = {(const XrCompositionLayerBaseHeader*)&projection,
                                                     (const XrCompositionLayerBaseHeader*)&quad};
    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
    float frame = 0;

    FakeGame() {
        projection.viewCount = 2;
        projection.views = views;
        projection.space = (XrSpace)(uintptr_t)0x51;
        quad.space = (XrSpace)(uintptr_t)0x52;
        quad.subImage.swapchain = (XrSwapchain)(uintptr_t)0xC2;
        quad.size = {1.0f, 0.5f};
        for (auto& v : views) {
            v.subImage.swapchain = (XrSwapchain)(uintptr_t)0xC1;
            v.subImage.imageRect.extent = {3024, 2536};
        }
        info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        info.layerCount = 2;
        info.layers = layers;
    }
    // After xrBeginFrame: the next frame's poses and FOVs over the last one's.
    void Next(XrTime displayTime) {
        ++frame;
        for (auto& v : views) {
            v.pose.position.x = frame;
            v.fov = {-0.9f - frame / 10000, 0.9f, 0.8f, -0.8f};
        }
        quad.pose.position.x = -frame;
        info.displayTime = displayTime;
    }
};
