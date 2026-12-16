#pragma once

#include <atomic>
#include <string>

#include <linux/videodev2.h>

// Nv12 由 ISP 处理后直显，Portrait 由 RGA 旋转完整画面。
enum class PreviewPath { Nv12, Rga, Cpu, Portrait, PortraitRgb };

struct PreviewConfig {
    PreviewPath path = PreviewPath::Portrait;
    std::string device = "/dev/video0";
    std::string drmDevice = "/dev/dri/card0";
    v4l2_rect crop{1316, 8, 1206, 2144}; // 4K 源图内偶数对齐的最大 9:16 区域。
    int seconds = 10;
    bool async = false;
    bool osd = false;
    bool yolo = false;

    bool isPortrait() const { return path == PreviewPath::Portrait || path == PreviewPath::PortraitRgb; }
};

// 连续预览，退出时释放显示和采集资源。
void displayStream(const PreviewConfig& config, const std::atomic<bool>& stopRequested);
