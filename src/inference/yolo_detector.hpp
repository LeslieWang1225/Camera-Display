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

struct Detection {
    int left, top, right, bottom;
    float score;
    std::string name;
    unsigned trackId = 0;
};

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
    void enable(bool on);
    void start(const std::string& device, int targetWidth, int targetHeight);
    void finish();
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
