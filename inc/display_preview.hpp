#pragma once

#include <csignal>
#include <string>

#include <linux/videodev2.h>

// Nv12 由 ISP 处理后直显，Rga 和 Cpu 使用独立 RGB 显示缓冲。
enum class PreviewPath { Nv12, Rga, Cpu };

struct PreviewConfig {
    PreviewPath path = PreviewPath::Nv12;
    std::string device = "/dev/video0";
    std::string drmDevice = "/dev/dri/card0";
    v4l2_rect crop{1316, 8, 1206, 2144}; // 4K 源图内偶数对齐的最大 9:16 区域。
    int seconds = 10;
};

// 连续预览，退出时释放显示和采集资源。
void displayStream(const PreviewConfig& config, const volatile std::sig_atomic_t& stopRequested);
