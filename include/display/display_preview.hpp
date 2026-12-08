#pragma once

#include <csignal>
#include <string>

#include <linux/videodev2.h>

enum class PreviewPath { Nv12, Rga };

struct PreviewConfig {
    PreviewPath path = PreviewPath::Nv12;
    std::string device = "/dev/video0";
    std::string drmDevice = "/dev/dri/card0";
    v4l2_rect crop{1344, 56, 1152, 2048};
    int seconds = 10;
};

void displayStream(const PreviewConfig& config, const volatile std::sig_atomic_t& stopRequested);
