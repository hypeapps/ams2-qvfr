// Dynamic environment-map rate ([quad] envmap_every, live).
// The game updates its dynamic car-reflection cubemap every frame in three task stages:
// CDynEnvMapGather -> CDynEnvMapRender (workers) -> CFinishDynEnvMapRender (render thread, x2).
// Rate draws them in every n-th frame only; skipped frames call Finish without Execute so the
// game reuses the previous frame's cubemap, saving both GPU and CPU time.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>

namespace qvfr::envmap {

enum class Task : uint8_t { None, Gather, Record, Play };

inline Task TaskOf(const char* className) {
    if (!strcmp(className, "CDynEnvMapGather")) return Task::Gather;
    if (!strcmp(className, "CDynEnvMapRender")) return Task::Record;
    if (!strcmp(className, "CFinishDynEnvMapRender")) return Task::Play;
    return Task::None;
}

constexpr int kMaxEvery = 4;

class Rate {
public:
    void Set(int every) {
        const int v = every < 1 ? 1 : every > kMaxEvery ? kMaxEvery : every;
        every_.store(v, std::memory_order_relaxed);
    }
    int Every() const { return every_.load(std::memory_order_relaxed); }
    bool On() const { return every_.load(std::memory_order_relaxed) > 1; }

    // A new frame graph: draw on the first frame so the cubemap is populated.
    void Restart() {
        drawn_ = false;
        decidedFrame_.store(kNone, std::memory_order_relaxed);
        skipFrame_.store(kNone, std::memory_order_relaxed);
    }

    // Thread-safe across Gather/Record/Play: the first Gather in a frame decides for that frame.
    // When stagger is true (mirrors_every == 2) and envmap_every == 2, runs on the opposite phase
    // from mirrors so both heavy pre-eye passes never land on the same frame.
    bool Skip(Task task, uint64_t frame, bool stagger = false, bool mirrorsSkippedThisFrame = false) {
        if (task == Task::None) return false;
        if (task == Task::Gather) {
            uint64_t prev = decidedFrame_.exchange(frame, std::memory_order_acq_rel);
            if (prev != frame) {
                const int every = every_.load(std::memory_order_relaxed);
                const bool recent = drawn_ && frame - lastFrame_ <= kMaxEvery;
                if (recent && every == 2 && stagger) {
                    since_ = (mirrorsSkippedThisFrame || since_ >= 1) ? 0 : 1;
                } else {
                    since_ = recent && since_ + 1 < every ? since_ + 1 : 0;
                }
                drawn_ = true;
                lastFrame_ = frame;
                skipFrame_.store(since_ ? frame : kNone, std::memory_order_release);
                if (since_)
                    skipped.fetch_add(1, std::memory_order_relaxed);
                else if (every > 1)
                    kept.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return skipFrame_.load(std::memory_order_acquire) == frame;
    }

    std::atomic<uint64_t> kept{0}, skipped{0};

private:
    static constexpr uint64_t kNone = ~0ull;
    std::atomic<int> every_{1};
    int since_ = 0;
    bool drawn_ = false;
    uint64_t lastFrame_ = 0;
    std::atomic<uint64_t> decidedFrame_{kNone};
    std::atomic<uint64_t> skipFrame_{kNone};
};

}  // namespace qvfr::envmap
