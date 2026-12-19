#pragma once

#include <atomic>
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
    ~YoloDetector();
    void start();
    void finish();
    bool read(Detections& result);
    int benchmark();

private:
    int run(bool benchmark);
    std::atomic<bool> stop_{false};
    std::thread thread_;
    std::mutex mutex_;
    std::exception_ptr error_;
    Detections latest_;
};
