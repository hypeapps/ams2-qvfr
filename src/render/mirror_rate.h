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

    // Before the task runs in frame `frame`: true = it must not run.
    bool Skip(Task task, uint64_t frame) {
        if (task == Task::Gather) {
            since_ = every_ > 1 && since_ + 1 < every_ && drawn_ ? since_ + 1 : 0;
            drawn_ = true;
            skipFrame_ = since_ ? frame : kNone;
            ++(since_ ? skipped : kept);
        }
        return task != Task::None && skipFrame_ == frame;
    }

    uint64_t kept = 0, skipped = 0;  // frames; for the log

private:
    static constexpr uint64_t kNone = ~0ull;
    int every_ = 1;
    int since_ = 0;        // frames since the mirrors were drawn
    bool drawn_ = false;   // once at least
    uint64_t skipFrame_ = kNone;
};

}  // namespace qvfr::mirrors
