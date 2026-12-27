// Durations in 800 equal buckets (of 5 us: up to 4 ms): count, mean, quantiles and maximum without keeping the samples.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>

namespace qvfr {

class TimeHist {
    static constexpr int kBuckets = 800;
    double stepMs_;
    uint32_t n_[kBuckets + 1] = {};  // the last one: longer
    uint64_t count_ = 0;
    double sum_ = 0, max_ = 0;

public:
    TimeHist(double stepMs = 0.005) : stepMs_(stepMs) {}
    void Add(double ms) {
        ms = (std::max)(ms, 0.0);
        ++n_[(int)(std::min)(ms / stepMs_, (double)kBuckets)];
        max_ = (std::max)(max_, ms);
        sum_ += ms;
        ++count_;
    }
    double Mean() const { return count_ ? sum_ / (double)count_ : 0; }
    // The upper edge of the bucket with quantile `q`; the longest one when it is past the buckets.
    double Quantile(double q) const {
        uint64_t left = (uint64_t)(q * (double)count_);
        for (int i = 0; i < kBuckets; ++i) {
            if (n_[i] > left) return (std::min)((i + 1) * stepMs_, max_);
            left -= n_[i];
        }
        return max_;
    }
    // "1234x mean 0.171 p50 0.170 p99 0.210 max 0.480"
    std::string Text() const {
        if (!count_) return "none";
        char buf[128];
        snprintf(buf, sizeof(buf), "%llux mean %.3f p50 %.3f p99 %.3f max %.3f", (unsigned long long)count_,
                 Mean(), Quantile(0.5), Quantile(0.99), max_);
        return buf;
    }
};

}  // namespace qvfr
