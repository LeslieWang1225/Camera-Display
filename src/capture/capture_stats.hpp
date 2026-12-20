#pragma once

#include "v4l2_capture.hpp"
#include <cstdio>

// 统一按驱动时间戳计算采集帧率。未知帧率时不推断跳重配对。
struct CaptureStats {
    uint32_t count = 0;
    // gaps 记录缺失序号数，pairs 单列时间吻合的跳号与重号组合。
    uint64_t gaps = 0, pairs = 0;

    double fps() const
    {
        return count > 1 && lastUs > firstUs ? (count - 1) * 1000000.0 / (lastUs - firstUs) : 0;
    }

    void observe(const CameraFrame& frame, unsigned sensorFps = 0)
    {
        const auto step = frame.sequence - previous;
        const auto period = sensorFps ? 1000000u / sensorFps : 0;
        const auto delta = frame.timestampUs - lastUs;
        // 单段最接近一个帧周期，两段合计允许四分之一周期的偏差。
        const bool onTime = period && lastUs && delta > period / 2 && delta < period * 3 / 2;
        // RKISP 偶发 N、N+2、N+2。两段时间和总时长都吻合才单列，未配对仍算缺帧。
        if (pendingUs && !step && onTime && pendingUs + delta >= period * 7 / 4 &&
            pendingUs + delta <= period * 9 / 4) {
            --gaps;
            ++pairs;
        }
        pendingUs = 0;
        // 无符号差值支持序号回绕，半区间限制排除倒退序号。
        if (count && step > 1 && step < (uint32_t(1) << 31)) {
            if (!gaps && !pairs)
                std::fprintf(stderr, "Capture sequence jump after %u frames: %u -> %u delta_us=%llu\n",
                             count, previous, frame.sequence,
                             static_cast<unsigned long long>(frame.timestampUs > lastUs ? delta : 0));
            gaps += step - 1;
            if (step == 2 && onTime) pendingUs = delta;
        }
        if (!count) firstUs = frame.timestampUs;
        lastUs = frame.timestampUs;
        previous = frame.sequence;
        ++count;
    }

private:
    uint32_t previous = 0;
    uint64_t firstUs = 0, lastUs = 0, pendingUs = 0;
};
