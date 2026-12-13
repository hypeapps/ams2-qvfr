// Frame generation's Automatic ([framegen] mode=auto): the game at the full refresh while it holds it, 2x only while it
// cannot. Plain arithmetic on the game's frames, so qvfr_proxy_smoke --framegen runs it on made-up times.
//
// Fed once per frame of the game: the refresh period, the frame's interval (xrEndFrame to xrEndFrame), its CPU need (that
// interval without the time the runtime and the pacing held it) and its GPU time. Both needs can be measured at 2x.
// - At the full rate: 2x when the delivered rate falls under `belowShare` of the refresh over the last kFullWindow frames,
//   or by kBurstMargin more over the last kBurstWindow.
// - At 2x: the full rate when the larger need (90th percentile of the last kTwoXWindow frames) fits a refresh divided by
//   belowShare x (1 + headroomShare), after kHoldNs and the wait that grows with each short full-rate stretch (kBackoffNs
//   to kBackoffMaxNs): a prediction that was wrong is not tried again at once.
// - An interval over kStallPeriods (loading, a pause) does not count; after kGapNs without a frame the mode's window and
//   hold start over.
// - A runtime can report the period of a game it holds at half or a third of the refresh as twice or three times the
//   refresh's (SteamVR does). It is brought back to the shortest one seen, or such a game would seem to hold the refresh.
//
// Ported from Sim-QVFR (src/layer/framegen.h, FramegenAutomatic), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>

namespace qvfr::framegen {

class Automatic {
public:
    enum class Mode { TwoX, Full };
    static constexpr int kFullWindow = 72, kTwoXWindow = 108, kBurstWindow = 10;
    static constexpr double kBurstMargin = 0.10, kStallPeriods = 4.0;
    static constexpr int64_t kGapNs = 1'000'000'000;
    static constexpr int64_t kHoldNs = 5'000'000'000, kShortFullNs = 30'000'000'000;
    static constexpr int64_t kBackoffNs = 10'000'000'000, kBackoffMaxNs = 60'000'000'000;

    double belowShare = 0.95;     // 2x below this share of the refresh
    double headroomShare = 0.25;  // the full rate again with this much more

    struct Switch {
        bool happened = false;
        Mode to = Mode::TwoX;
        double cpuMs = 0, gpuMs = 0;  // to the full rate: the needs it went on
        double delivered = 0;         // to 2x: the delivered share of the refresh
    };
    struct Time {
        double twoXSeconds = 0, fullSeconds = 0;
        int switches = 0;
    };

    Mode Now() const { return mode_; }
    // The need under which 2x ends, at the last frame's refresh.
    int64_t ReturnNeedNs() const { return (int64_t)((double)refreshNs_ / (belowShare * (1 + headroomShare))); }
    void SettingsChanged() { backoffNs_ = 0; }  // the new setting is tried after the hold
    Time TakeTime() { return std::exchange(time_, Time{}); }

    Switch Frame(int64_t nowNs, int64_t periodNs, int64_t intervalNs, int64_t cpuNs, int64_t gpuNs) {
        Switch s;
        // A longer gap is no time in a mode: frame generation was off or the game loaded.
        if (lastNs_ > 0 && nowNs > lastNs_ && nowNs - lastNs_ < kGapNs) {
            (mode_ == Mode::TwoX ? time_.twoXSeconds : time_.fullSeconds) += (double)(nowNs - lastNs_) / 1e9;
        } else {
            sinceNs_ = nowNs;
            count_ = 0;
        }
        lastNs_ = nowNs;
        if (periodNs <= 0) return s;
        shortestNs_ = shortestNs_ > 0 ? std::min(shortestNs_, periodNs) : periodNs;
        periodNs /= std::max<int64_t>(1, (periodNs + shortestNs_ / 2) / shortestNs_);
        refreshNs_ = periodNs;
        if ( (double)intervalNs > kStallPeriods * (double)periodNs) return s;
        if (mode_ == Mode::Full) {
            intervals_[count_++ % kFullWindow] = intervalNs;
            auto delivered = [&](int frames) {
                if (count_ < (uint64_t)frames) return 1.0;
                int64_t sum = 0;
                for (int i = 0; i < frames; ++i) sum += intervals_[(count_ - 1 - i) % kFullWindow];
                return sum > 0 ? (double)frames * (double)periodNs / (double)sum : 1.0;
            };
            const double burst = delivered(kBurstWindow), longer = delivered(kFullWindow);
            const bool burstLow = burst < belowShare - kBurstMargin;
            if (!burstLow && longer >= belowShare) return s;
            s.delivered = burstLow ? burst : longer;
            backoffNs_ = nowNs - sinceNs_ >= kShortFullNs ? kBackoffNs
                         : backoffNs_ > 0                 ? std::min(backoffNs_ * 2, kBackoffMaxNs)
                                                          : kBackoffNs;
            SwitchTo(Mode::TwoX, nowNs, s);
            return s;
        }
        cpu_[count_ % kTwoXWindow] = cpuNs;
        gpu_[count_ % kTwoXWindow] = gpuNs;
        if (++count_ < (uint64_t)kTwoXWindow) return s;
        auto p90 = [](std::array<int64_t, kTwoXWindow> v) {
            std::nth_element(v.begin(), v.begin() + kTwoXWindow * 9 / 10, v.end());
            return v[kTwoXWindow * 9 / 10];
        };
        const int64_t cpu = p90(cpu_), gpu = p90(gpu_);
        s.cpuMs = (double)cpu / 1e6;
        s.gpuMs = (double)gpu / 1e6;
        if (std::max(cpu, gpu) < ReturnNeedNs() && nowNs - sinceNs_ >= std::max(kHoldNs, backoffNs_))
            SwitchTo(Mode::Full, nowNs, s);
        return s;
    }

private:
    void SwitchTo(Mode to, int64_t nowNs, Switch& s) {
        mode_ = to;
        sinceNs_ = nowNs;
        count_ = 0;
        ++time_.switches;
        s.happened = true;
        s.to = to;
    }

    Mode mode_ = Mode::TwoX;
    int64_t lastNs_ = 0, sinceNs_ = 0, backoffNs_ = 0;
    int64_t shortestNs_ = 0, refreshNs_ = 0;
    uint64_t count_ = 0;  // frames in the mode's window
    std::array<int64_t, kTwoXWindow> cpu_{}, gpu_{};
    std::array<int64_t, kFullWindow> intervals_{};
    Time time_;
};

}  // namespace qvfr::framegen
