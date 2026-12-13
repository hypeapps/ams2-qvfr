// Frame generation's timing: when the game starts a frame and which refresh that frame is for. Plain arithmetic, so
// qvfr_proxy_smoke --framegen runs it on made-up times; framegen.cpp has the threads.
//
// Every refresh of the headset is a slot, counted by the presenter's frames with the runtime. The game starts a frame in
// every slot or, at 2x, in every other one, and its frame is due `lead` slots later. The presenter shows in each slot the
// newest finished frame that is due: as it is in its own slot, moved on by the slots past it in a later one. What is seen
// so stays a fixed time behind the game whatever its frame times do: an early frame waits for its slot, a late one is
// moved on to where it should be by then.
//
// The lead follows the game: one more when its frames come late, one less when they have been ready a slot early for a
// while. The second try after a wrong one waits longer. It stays under two frames of the game: with two images per
// swapchain a longer one would hold the game under its pace.
#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>

namespace qvfr::framegen {

class Pace {
public:
    static constexpr int kStartLead = 2;
    static constexpr int kLateWindow = 32, kLateFrames = 4;     // that many late ones of so many: the lead grows
    static constexpr int kSpareFrames = 144, kSpareMax = 2304;  // ready a slot early in a row: it shrinks
    static constexpr int64_t kStallSlots = 20;                  // a frame that took longer is a load, not the game's pace

    struct Slot {
        int64_t index = 0;    // counts every refresh, also those the runtime skipped
        int64_t time = 0;     // its display time
        int64_t spanned = 0;  // refreshes since the slot before
    };
    struct Frame {           // a frame of the game
        int64_t slot = 0;    // started in
        int64_t due = 0;
        int64_t before = 0;  // the due slot of the frame before it, 0 without
        int64_t time = 0;    // the display time of `due`
    };

    // ---- the presenter
    // A frame begun for the display time `time`. A runtime can report the period of an application that is late as twice
    // the refresh's or more (SteamVR does): the shortest one seen counts.
    const Slot& Tick(int64_t time, int64_t period) {
        if (period > 0) {
            shortest_ = shortest_ > 0 ? std::min(shortest_, period) : period;
            period_ = period / std::max<int64_t>(1, (period + shortest_ / 2) / shortest_);
        }
        slot_.spanned = 1;
        if (slot_.time > 0 && time > slot_.time && period_ > 0)
            slot_.spanned = std::max<int64_t>(1, (time - slot_.time + period_ / 2) / period_);
        slot_.index += slot_.spanned;
        slot_.time = time;
        return slot_;
    }
    // A frame that is shown for the first time, `ready` the slot it was found finished in (its due slot or later: late).
    void Shown(const Frame& f, int64_t ready) {
        if (ready - f.slot > kStallSlots) return;
        const bool late = ready > f.due;
        late_ = late_ << 1 | (late ? 1u : 0u);
        if (late && std::popcount(late_) >= kLateFrames) {
            if (lead_ < 2 * every_) {
                ++lead_;
                if (shrunk_) spareNeeded_ = std::min(spareNeeded_ * 2, kSpareMax);
                shrunk_ = false;
            }
            late_ = 0;
            spare_ = 0;
            return;
        }
        // Frames made with another lead tell nothing about this one.
        spare_ = ready - f.slot < lead_ ? spare_ + 1 : 0;
        if (spare_ < spareNeeded_ || lead_ <= 1) return;
        --lead_;
        shrunk_ = true;
        spare_ = 0;
        late_ = 0;
    }

    // ---- the game
    // It may start its next frame, with `every` slots to a frame (1, or 2 at 2x).
    bool Ready(int every) const { return slot_.index > 0 && (!started_ || slot_.index >= started_ + every); }
    Frame Start(int every) {
        if (every != every_) {
            every_ = every;
            lead_ = kStartLead;
            late_ = 0;
            spare_ = 0;
            spareNeeded_ = kSpareFrames;
            shrunk_ = false;
        }
        Frame f;
        f.slot = started_ = slot_.index;
        f.due = std::max(slot_.index + lead_, due_ + 1);
        f.before = due_;
        f.time = slot_.time + (f.due - slot_.index) * period_;
        due_ = f.due;
        return f;
    }

    const Slot& Now() const { return slot_; }
    int64_t Period() const { return period_; }  // a refresh, 0 not known yet
    int Lead() const { return lead_; }

private:
    Slot slot_;
    int64_t period_ = 0, shortest_ = 0;
    int64_t started_ = 0, due_ = 0;
    int every_ = 1, lead_ = kStartLead;
    uint32_t late_ = 0;  // the last frames, a bit each
    int spare_ = 0, spareNeeded_ = kSpareFrames;
    bool shrunk_ = false;  // the last change made the lead shorter
};

// The share of its vectors' span a frame is moved on by, `slots` past its due one. `planned` slots lie between the game's
// last two frames, whose vectors span `stepNs` of its time (0: not known).
inline float MoveOn(int64_t slots, int64_t planned, int64_t periodNs, int64_t stepNs) {
    if (slots <= 0) return 0;
    const double plan = (double)slots / (double)std::max<int64_t>(1, planned);
    const double is = stepNs > 0 ? (double)(slots * periodNs) / (double)stepNs : plan;
    return (float)std::min(1.0, std::clamp(is, 0.7 * plan, 1.3 * plan));
}

}  // namespace qvfr::framegen
