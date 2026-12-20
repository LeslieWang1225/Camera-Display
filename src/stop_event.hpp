#pragma once

#include <atomic>

// 停止标志供计算线程检查，eventfd 唤醒阻塞中的 poll。
class StopEvent {
public:
    StopEvent();
    ~StopEvent();
    StopEvent(const StopEvent&) = delete;
    StopEvent& operator=(const StopEvent&) = delete;
    int fd() const { return fd_; }
    explicit operator bool() const { return requested_.load(); }
    // 可重复请求，同时设置标志并唤醒文件描述符等待者。
    void request() noexcept;
    void reset();

private:
    int fd_;
    std::atomic<bool> requested_{false};
};
