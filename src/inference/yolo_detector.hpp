#pragma once

#include "stop_event.hpp"
#include <condition_variable>
#include <memory>
#include <chrono>
#include <exception>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// 坐标已映射到目标显示画面，trackId 由跟踪器分配。
struct Detection {
    int left, top, right, bottom;
    float score;
    std::string name;
    unsigned trackId = 0;
};

// 一次结果快照；代次用于判断更新，发布时间用于统计延迟。
struct Detections {
    unsigned generation = 0;
    std::vector<Detection> boxes;
    std::chrono::steady_clock::time_point published{};
};

// 只发布最新结果，不持有主路图像。
class YoloDetector {
public:
    YoloDetector();
    ~YoloDetector();
    // 关闭时唤醒采集等待；模型保留以供下次开启复用。
    void enable(bool on);
    void start(const std::string& device, int targetWidth, int targetHeight);
    void finish();
    // 仅在代次变化时复制最新快照，并转交后台异常。
    void read(Detections& result);

private:
    void run(const std::string& device);
    int width_ = 0, height_ = 0;
    struct Model;
    std::unique_ptr<Model> model_;
    StopEvent stop_;
    std::condition_variable wake_;
    bool enabled_ = false, closing_ = false;
    std::chrono::steady_clock::time_point stoppedAt_{};
    std::thread thread_;
    std::mutex mutex_;
    std::exception_ptr error_;
    Detections latest_;
};
