#pragma once

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <vector>

using ProfileClock = std::chrono::steady_clock;

inline double profileMs(ProfileClock::time_point start, ProfileClock::time_point end)
{
    return std::chrono::duration<double, std::milli>(end - start).count();
}

class PipelineProfile {
public:
    const bool enabled = std::getenv("COURSE_PROFILE") != nullptr;

    void reset() { samples_.clear(); }

    void add(double milliseconds)
    {
        if (enabled)
            samples_.push_back(milliseconds);
    }

    void print(const char* stage)
    {
        if (samples_.empty())
            return;
        std::sort(samples_.begin(), samples_.end());
        const auto count = samples_.size();
        const auto p95 = samples_[(count - 1) * 95 / 100];
        const auto mean = std::accumulate(samples_.begin(), samples_.end(), 0.0) / count;
        std::printf("profile stage=%s n=%zu mean=%.3f p95=%.3f max=%.3f\n",
                    stage, count, mean, p95, samples_.back());
    }

private:
    std::vector<double> samples_;
};
