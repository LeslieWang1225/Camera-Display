#pragma once

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <vector>

using ProfileClock = std::chrono::steady_clock;

// 使用单调时钟计算阶段耗时，单位为毫秒。
inline double profileMs(ProfileClock::time_point start, ProfileClock::time_point end)
{
    return std::chrono::duration<double, std::milli>(end - start).count();
}

// 由 COURSE_PROFILE 控制采样，汇总均值、P95 和最大值。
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
        // 原地排序仅用于统计，调用后不再保留采样顺序。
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
