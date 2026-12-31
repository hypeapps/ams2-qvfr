// The game draws the view to the back (one image, every mirror of the car shows a part of it) anew in every frame, in
// three tasks: the scene behind the car is gathered, the draws are recorded on worker threads, the recordings are played
// on the render thread. The more cars are behind, the more it costs these threads and the GPU. Rate has it drawn in
// every n-th frame only: the mirrors show the last image in between, as nothing else writes it.
//
// A skipped task only gets the engine's Finish, which is what the game does itself while its mirrors are off. The three
// are skipped together or not at all: the first one decides for its frame.
#pragma once

#include <cstdint>
#include <cstring>

namespace qvfr::mirrors {

enum class Task : uint8_t { None, Gather, Record, Play };

// The task of an engine class.
inline Task TaskOf(const char* className) {
    if (!strcmp(className, "CHUDMirrorSceneGather")) return Task::Gather;
    if (!strcmp(className, "CHUDMirrorRender")) return Task::Record;
    if (!strcmp(className, "CHUDMirrorRenderFinish")) return Task::Play;
    return Task::None;
}

constexpr int kMaxEvery = 4;

// Render thread only.
class Rate {
public:
    // Every n-th frame, 1 = every frame. Counts from the next frame's first task.
    void Set(int every) { every_ = every < 1 ? 1 : every > kMaxEvery ? kMaxEvery : every; }
    int Every() const { return every_; }
    // Whether some frames go without: else Skip needs no call.
    bool On() const { return every_ > 1; }
    // Whether mirror tasks actually ran on `frame` or the immediately preceding frame.
    bool ActiveOn(uint64_t frame) const { return On() && drawn_ && frame - lastFrame_ <= 1; }
    // Whether mirrors skipped (or will skip) on `frame`, independent of task order.
    bool SkippedOn(uint64_t frame) const {
        if (!On()) return false;
        if (lastFrame_ == frame) return skipFrame_ == frame;
        const bool recent = drawn_ && frame - lastFrame_ <= kMaxEvery;
        return recent && since_ + 1 < every_;
    }

    // The next frame draws them (a new frame graph: its image may be a new, empty texture).
    void Restart() { drawn_ = false; }

    // Before the task runs in frame `frame`: true = it must not run. After more than kMaxEvery frames without the tasks
    // (a menu, loading) the image is an old one: the first frame draws it.
    bool Skip(Task task, uint64_t frame) {
        if (task == Task::Gather) {
            const bool recent = drawn_ && frame - lastFrame_ <= kMaxEvery;
            since_ = recent && since_ + 1 < every_ ? since_ + 1 : 0;
            drawn_ = true;
            lastFrame_ = frame;
            skipFrame_ = since_ ? frame : kNone;
            if (since_)
                ++skipped;
            else if (On())
                ++kept;
        }
        return task != Task::None && skipFrame_ == frame;
    }

    uint64_t kept = 0, skipped = 0;  // frames while On; for the log

private:
    static constexpr uint64_t kNone = ~0ull;
    int every_ = 1;
    int since_ = 0;        // frames since the mirrors were drawn
    bool drawn_ = false;   // once at least since Restart
    uint64_t lastFrame_ = 0;  // the latest frame with the tasks
    uint64_t skipFrame_ = kNone;
};

}  // namespace qvfr::mirrors
