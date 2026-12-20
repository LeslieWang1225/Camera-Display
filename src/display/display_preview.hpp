#pragma once

#include "stop_event.hpp"
#include <functional>
#include <mutex>
#include <string>

#include <linux/videodev2.h>

class AiqManager;
class DsiOutput;
class YoloDetector;
class QImage;
class QRegion;

// 交互层只接收图层和计数，不接触相机像素。
struct PreviewPanel {
    // 检测开关与重绘回调由界面和绘制线程共享，访问时需持锁。
    std::mutex control;
    bool detect = false;
    int64_t toggleUs = 0;
    std::function<void()> redraw;
    virtual int headerHeight() const = 0;
    virtual const QImage& paint(unsigned captured, unsigned displayed, unsigned samples,
                                bool detecting, QRegion& dirty) = 0;
    virtual ~PreviewPanel() = default;
};

// 将待机画面复制到显示图层，并等待停止事件。
void displayStandby(DsiOutput& display, const uint8_t* pixels, uint32_t pitch, const StopEvent& stop);
int runCameraUi(int argc, char** argv, const StopEvent& quit);

// 默认由 RGA 旋转全幅 NV12，CPU 路径使用相同视野和方向。
enum class PreviewPath { Rga, Cpu };

// 汇总预览选项；detector 与 panel 均由调用方持有。
struct PreviewConfig {
    PreviewPath path = PreviewPath::Rga;
    std::string device, selfPath;
    std::string drmDevice = "/dev/dri/card0";
    v4l2_rect crop{}; // 默认为完整 ISP 视野。
    int seconds = 10;
    bool async = false;
    bool osd = false;
    bool yolo = false;
    YoloDetector* detector = nullptr;
    PreviewPanel* panel = nullptr;
    unsigned sensorFps = 0; // 未指定时严格按序号统计。
};

// 连续预览，退出时释放显示和采集资源。
void displayStream(const PreviewConfig& config, DsiOutput& display, AiqManager& aiq, const StopEvent& stopRequested);
