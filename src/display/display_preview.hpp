#pragma once

#include <atomic>
#include <stdexcept>
#include <string>

#include <linux/videodev2.h>

struct AiqStartupError : std::runtime_error {
    AiqStartupError() : std::runtime_error("RKAIQ startup failed: ISP 3A modules inactive") {}
};

// 交互层只接收图层和计数，不接触相机像素。
struct PreviewPanel {
    std::atomic<bool> detect{false};
    virtual void paint(uint8_t* pixels, uint32_t pitch, unsigned captured, unsigned displayed,
                       unsigned samples, bool detecting) = 0;
    virtual ~PreviewPanel() = default;
};

void displayStandby(const uint8_t* pixels, const std::atomic<bool>& stop);
int runCameraUi(int argc, char** argv, const std::atomic<bool>& quit);

// 默认由 RGA 旋转全幅 NV12，另保留 ISP 直显和 CPU 对照。
enum class PreviewPath { Rga, DmaBufDirect, Cpu };

struct PreviewConfig {
    PreviewPath path = PreviewPath::Rga;
    std::string device = "/dev/video0";
    std::string drmDevice = "/dev/dri/card0";
    v4l2_rect crop{1316, 8, 1206, 2144}; // 4K 源图内偶数对齐的最大 9:16 区域。
    int seconds = 10;
    bool async = false;
    bool osd = false;
    bool yolo = false;
    PreviewPanel* panel = nullptr;
    unsigned sensorFps = 0; // 未指定时严格按序号统计。
};

// 连续预览，退出时释放显示和采集资源。
void displayStream(const PreviewConfig& config, const std::atomic<bool>& stopRequested);
