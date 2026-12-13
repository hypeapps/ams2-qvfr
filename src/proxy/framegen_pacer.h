// Frame generation 2x, the pacing: the state machine that holds the game at half the headset's refresh and fills every
// other display slot itself. Apart from the OpenXR layer (framegen.cpp gives it the runtime's calls), so
// qvfr_proxy_smoke --framegen runs it against a fake runtime on a virtual clock.
//
// Ported from Sim-QVFR (src/layer/framegen.h, its one-thread path), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
//
// The game's frame N goes to the runtime as always. The runtime's xrWaitFrame for the slot after it starts early, on a
// worker, as soon as the game's xrBeginFrame for N returned (OpenXR lets the next wait start once the frame is begun),
// so it returns at that slot's own wake-up even when the game's frame runs past it (SteamVR returns it at once and
// holds the next xrBeginFrame until the slot instead). At the game's next xrWaitFrame the pacer joins that wait, runs the
// runtime's xrBeginFrame and xrEndFrame for the slot (frame N shown again), then the runtime's xrWaitFrame once more on
// the game's thread: that state is the game's. The runtime always sees wait, begin, end in order: one wait in flight at
// most, and no frame begun before the one before it ended.
//
// - RealEnded(): the game's xrEndFrame went to the runtime; `kept`: it can be shown again.
// - Began(): the game's xrBeginFrame succeeded: armed, the early wait for the slot after starts.
// - Wait(): the game's xrWaitFrame. Armed with a kept frame: the slot between filled, then the game's own wait.
//   Otherwise the runtime's wait as it is (Kind::Real) or the early wait's state (Kind::Joined). Not filled (the
//   runtime's first state given to the game): its shouldRender false, a display time past the slot right after the kept
//   frame's (a missed slot: the game was too slow for it), or the runtime's xrBeginFrame failed.
// - coverLate: a slot two refreshes after the kept frame is filled too, so a late frame of the game still gets its
//   in-between and the next one keeps two refreshes.
//   On a missed slot a runtime may hand back the later slot's state before that slot's own wake-up. The game is then
//   held until that wake-up (sleepUntil), as the runtime's own wait would have held it. The wake-up is the display time
//   less the runtime's usual lead (the median of display time minus return time over its recent waits that held; the
//   offset between the two clocks is in it too).
// - An error of the runtime on an inserted frame never reaches the game (OpenComposite ends the game on one): the game
//   gets a wait of its own. After kFailLimit inserted frames in a row failed the pacer gives up (GaveUp()).
// - Drain(): the session ends: a pending early wait joined, nothing kept.
#pragma once

#include <openxr/openxr.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <utility>

namespace qvfr::framegen {

class Pacer {
public:
    struct Runtime {
        std::function<XrResult(XrFrameState& state)> wait;  // the runtime's xrWaitFrame on this thread
        std::function<XrResult()> begin;                    // the runtime's xrBeginFrame
        std::function<void(XrTime displayTime)> prepare;    // before that: the slot's picture (unset: none to make)
        std::function<XrResult(XrTime displayTime)> endInserted;  // the kept frame through the runtime's xrEndFrame
        // The runtime's xrWaitFrame started on the worker, and joined: its result, its state and when (the clock's ns) it
        // returned. Unset: every wait runs inline.
        std::function<void()> startWait;
        std::function<XrResult(XrFrameState& state, int64_t& returnedNs)> joinWait;
        std::function<void(int64_t untilNs)> sleepUntil;  // unset: a missed slot is not held
    };
    using Clock = std::function<int64_t()>;  // monotonic, nanoseconds
    static constexpr int kFailLimit = 3;
    static constexpr int64_t kThrottleMinNs = 200'000;  // closer to the wake-up than this: not held
    static constexpr int64_t kLateNs = 1'000'000;       // an inserted frame begun later than this counts as late
    static constexpr int64_t kGapPeriods = 20;          // a longer gap between two frames is a load, not missed slots
    static constexpr double kCoverPeriods = 2.5;        // coverLate: the latest slot filled, past the kept frame

    enum class Kind {
        Real,         // the runtime's wait as it is (not armed, or nothing kept)
        Joined,       // the early wait's state given to the game (nothing kept, or disarmed meanwhile)
        Inserted,     // the slot between filled (or refused by the runtime); the game got the runtime's next wait
        Missed,       // the game was too slow for the slot after its frame: the runtime's state given to the game
        PassThrough,  // shouldRender false, or the runtime's wait or begin for the slot failed
    };
    struct Waited {
        Kind kind = Kind::Real;
        XrTime insertedTime = 0;    // the display time of the inserted frame the runtime took (0: none)
        double periodsAhead = 0;    // Missed: the slot's display time past the kept frame's, in periods
        int64_t throttledNs = 0;    // Missed: how long the game was held to the slot's wake-up
    };
    struct Span {  // a duration over many frames
        int64_t sum = 0, max = 0;
        uint64_t count = 0;
        void Add(int64_t ns) {
            sum += ns;
            max = std::max(max, ns);
            ++count;
        }
    };
    struct Stats {
        uint64_t real = 0, inserted = 0;  // frames the runtime took
        uint64_t missed = 0, passThrough = 0, joined = 0, notKept = 0;
        uint64_t covered = 0;             // of the inserted ones, two refreshes after the kept frame (coverLate)
        uint64_t early = 0;               // slots whose wait ran on the worker
        uint64_t late = 0;                // inserted frames begun more than kLateNs after the slot's wait returned
        uint64_t waitErrors = 0, beginErrors = 0, endErrors = 0;  // on the inserted frames
        uint64_t discarded = 0;           // XR_FRAME_DISCARDED from xrBeginFrame, the game's and the inserted ones
        // The refreshes between the first and the last frame the runtime took, those without a frame of their own, and
        // the gaps over kGapPeriods left out of both.
        uint64_t refreshes = 0, empty = 0, gaps = 0;
        Span interval;                                // the game's xrEndFrame to xrEndFrame
        Span firstWait, lateBy, begin, end, gameWait;  // of the slots between
        Span throttled;                               // missed slots held to their wake-up
    };

    explicit Pacer(Clock clock) : clock_(std::move(clock)) {}

    void RealEnded(XrResult result, XrTime displayTime, bool kept) {
        const int64_t now = clock_();
        if (lastEndNs_ && periodNs_ > 0 && now - lastEndNs_ <= kGapPeriods * periodNs_) stats_.interval.Add(now - lastEndNs_);
        lastEndNs_ = now;
        kept_ = false;
        if (XR_FAILED(result)) return;
        ++stats_.real;
        Submitted(displayTime);
        if (!kept) ++stats_.notKept;
        kept_ = kept;
        lastRealTime_ = displayTime;
    }

    void Began(XrResult result, bool armed, const Runtime& rt) {
        if (XR_FAILED(result)) return;
        if (result == XR_FRAME_DISCARDED) ++stats_.discarded;
        if (!armed || pending_ || gaveUp_ || !rt.startWait || !rt.joinWait) return;
        rt.startWait();
        pending_ = true;
    }

    XrResult Wait(bool armed, const Runtime& rt, XrFrameState& state, Waited& out) {
        out = {};
        const bool fill = armed && kept_ && !gaveUp_;
        kept_ = false;  // one slot between per frame of the game
        if (!pending_ && !fill) return GameWait(rt, state);
        const int64_t t0 = clock_();
        XrFrameState first{XR_TYPE_FRAME_STATE};
        int64_t returned = 0;
        XrResult r = XR_SUCCESS;
        const bool early = pending_;
        if (early) {
            pending_ = false;
            r = rt.joinWait(first, returned);
        } else {
            r = rt.wait(first);
            returned = clock_();
        }
        const int64_t held = clock_() - t0;
        if (XR_FAILED(r)) {  // no frame was waited for: the game's wait is its own, with its own result
            ++stats_.waitErrors;
            Failed();
            return PassGameWait(rt, state, out);
        }
        periodNs_ = first.predictedDisplayPeriod;
        if (!fill) {
            out.kind = Kind::Joined;
            ++stats_.joined;
            return Give(first, r, state);
        }
        if (early) ++stats_.early;
        return Fill(rt, first, r, returned, held, state, out);
    }

    // True: an early wait was pending.
    bool Drain(const Runtime& rt) {
        kept_ = false;
        if (!pending_) return false;
        pending_ = false;
        XrFrameState s{XR_TYPE_FRAME_STATE};
        int64_t returned = 0;
        rt.joinWait(s, returned);
        return true;
    }
    void Drop() { kept_ = false; }
    void Reset() {  // a new session (Drain() first); the stats stay
        kept_ = pending_ = gaveUp_ = false;
        failsInRow_ = 0;
        lastEndNs_ = periodNs_ = 0;
        lastRealTime_ = lastSubmitted_ = 0;
        leads_ = {};
        leadCount_ = 0;
    }

    bool coverLate = false;
    bool Kept() const { return kept_; }
    bool Pending() const { return pending_; }
    bool GaveUp() const { return gaveUp_; }
    // The game's own wait went to the runtime past the pacer (frame generation off).
    void NotePeriod(int64_t periodNs) { periodNs_ = periodNs; }
    int64_t Period() const { return periodNs_; }  // a refresh, 0 not known yet
    const Stats& Now() const { return stats_; }
    Stats Take() { return std::exchange(stats_, Stats{}); }
    // The runtime's usual lead (display time less the clock at its wait's return), 0 with fewer than 8 samples.
    int64_t Lead() const {
        if (leadCount_ < 8) return 0;
        const size_t n = std::min<size_t>(leadCount_, leads_.size());
        std::array<int64_t, kLeads> v = leads_;
        std::nth_element(v.begin(), v.begin() + n / 2, v.begin() + n);
        return v[n / 2];
    }

private:
    static XrResult Give(const XrFrameState& from, XrResult result, XrFrameState& to) {
        to.predictedDisplayTime = from.predictedDisplayTime;
        to.predictedDisplayPeriod = from.predictedDisplayPeriod;
        to.shouldRender = from.shouldRender;
        return result;
    }

    // The runtime's wait for the game's frame. One that held returned at the slot's wake-up: the lead sampled.
    XrResult GameWait(const Runtime& rt, XrFrameState& state) {
        const int64_t t0 = clock_();
        const XrResult r = rt.wait(state);
        if (XR_FAILED(r)) return r;
        periodNs_ = state.predictedDisplayPeriod;
        const int64_t now = clock_();
        if (now - t0 > kThrottleMinNs && state.predictedDisplayTime > 0)
            leads_[leadCount_++ % kLeads] = state.predictedDisplayTime - now;
        return r;
    }

    XrResult PassGameWait(const Runtime& rt, XrFrameState& state, Waited& out) {
        out.kind = Kind::PassThrough;
        ++stats_.passThrough;
        return GameWait(rt, state);
    }

    void Failed() {
        if (++failsInRow_ >= kFailLimit) gaveUp_ = true;
    }

    // The runtime took a frame for this display time.
    void Submitted(XrTime t) {
        if (lastSubmitted_ > 0 && t > lastSubmitted_ && periodNs_ > 0) {
            const int64_t spanned = (t - lastSubmitted_ + periodNs_ / 2) / periodNs_;
            if (spanned > kGapPeriods) {
                ++stats_.gaps;
            } else if (spanned >= 1) {
                stats_.refreshes += (uint64_t)spanned;
                stats_.empty += (uint64_t)(spanned - 1);
            }
        }
        lastSubmitted_ = t;
    }

    XrResult Fill(const Runtime& rt, const XrFrameState& first, XrResult firstResult, int64_t returnedNs, int64_t heldNs,
                  XrFrameState& state, Waited& out) {
        const XrDuration period = first.predictedDisplayPeriod;
        if (!first.shouldRender) {
            out.kind = Kind::PassThrough;
            ++stats_.passThrough;
            return Give(first, firstResult, state);
        }
        const XrDuration ahead = first.predictedDisplayTime - lastRealTime_;
        const bool skipped = period > 0 && ahead > period + period / 2;
        const bool cover = skipped && coverLate && (double)ahead <= kCoverPeriods * (double)period;
        if (skipped && !cover) {
            out.kind = Kind::Missed;
            ++stats_.missed;
            out.periodsAhead = (double)ahead / (double)period;
            if (const int64_t lead = Lead()) {
                const int64_t wake = first.predictedDisplayTime - lead, now = clock_();
                if (rt.sleepUntil && wake > now + kThrottleMinNs && wake - now < 2 * period) {  // further: a bad estimate
                    rt.sleepUntil(wake);
                    out.throttledNs = clock_() - now;
                    stats_.throttled.Add(out.throttledNs);
                }
            }
            return Give(first, firstResult, state);
        }
        if (rt.prepare) rt.prepare(first.predictedDisplayTime);
        const int64_t t1 = clock_();
        const XrResult begun = rt.begin();
        const int64_t t2 = clock_();
        if (XR_FAILED(begun)) {  // the runtime saw a wait and no begin: the game's xrBeginFrame is that frame's
            ++stats_.beginErrors;
            Failed();
            out.kind = Kind::PassThrough;
            ++stats_.passThrough;
            return Give(first, firstResult, state);
        }
        if (begun == XR_FRAME_DISCARDED) ++stats_.discarded;
        const XrResult ended = rt.endInserted(first.predictedDisplayTime);
        const int64_t t3 = clock_();
        out.kind = Kind::Inserted;
        if (XR_FAILED(ended)) {
            ++stats_.endErrors;
            Failed();
        } else {
            failsInRow_ = 0;
            ++stats_.inserted;
            stats_.covered += cover;
            out.insertedTime = first.predictedDisplayTime;
            Submitted(first.predictedDisplayTime);
        }
        const int64_t late = std::max<int64_t>(0, t1 - returnedNs);
        if (late > kLateNs) ++stats_.late;
        stats_.firstWait.Add(heldNs);
        stats_.lateBy.Add(late);
        stats_.begin.Add(t2 - t1);
        stats_.end.Add(t3 - t2);
        const XrResult second = GameWait(rt, state);
        stats_.gameWait.Add(clock_() - t3);
        return second;
    }

    static constexpr size_t kLeads = 31;
    Clock clock_;
    bool kept_ = false;
    bool pending_ = false;  // an early wait started and not joined
    bool gaveUp_ = false;
    int failsInRow_ = 0;
    int64_t lastEndNs_ = 0, periodNs_ = 0;
    XrTime lastRealTime_ = 0, lastSubmitted_ = 0;
    Stats stats_;
    std::array<int64_t, kLeads> leads_{};
    uint64_t leadCount_ = 0;
};

}  // namespace qvfr::framegen
