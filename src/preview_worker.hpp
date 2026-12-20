#pragma once

#include "capture/v4l2_capture.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

struct PreviewFrame {
    CameraFrame frame;
    uint32_t captured;
    uint32_t skipped;
    std::chrono::steady_clock::time_point dequeued;
};

// 显示线程只交还槽位，DQBUF 和 QBUF 始终由采集线程执行。
class PreviewWorker {
public:
    using Render = std::function<void(const PreviewFrame&)>;

    PreviewWorker(V4L2Capture& camera, bool async, Render render)
        : camera_(camera), async_(async), render_(std::move(render))
    {
        if (async_) {
            if (camera.bufferCount() < 6)
                throw std::runtime_error("Async preview requires six capture buffers");
            returned_.reserve(camera.bufferCount());
            thread_ = std::thread([this] { run(); });
        }
    }

    ~PreviewWorker() { join(); }

    void submit(const CameraFrame& frame, uint32_t captured,
                std::chrono::steady_clock::time_point dequeued)
    {
        if (!async_) {
            render_({frame, captured, 0, dequeued});
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (failure_)
                std::rethrow_exception(failure_);
            // 单槽队列仅替换尚未被显示线程取走的帧。
            if (pending_) {
                const auto currentStage = stage_.load(std::memory_order_relaxed);
                camera_.requeue(pending_->frame.index);
                ++skipped_;
                ++dropsDuring_[currentStage];
            }
            pending_ = PreviewFrame{frame, captured, skipped_, dequeued};
        }
        ready_.notify_one();
    }

    void release(uint32_t index)
    {
        if (!async_) {
            camera_.requeue(index);
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        returned_.push_back(index);
    }

    enum Stage { Idle, Osd, Process, Flip, Commit, Wait, StageCount };
    void stage(Stage value) { stage_.store(value, std::memory_order_relaxed); }
    const std::array<uint32_t, StageCount>& dropsDuring() const { return dropsDuring_; }

    void recycle()
    {
        if (!async_)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (failure_)
            std::rethrow_exception(failure_);
        for (auto index : returned_)
            camera_.requeue(index);
        returned_.clear();
    }

    uint32_t finish()
    {
        join();
        recycle();
        return skipped_;
    }

private:
    void join()
    {
        if (!thread_.joinable())
            return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        ready_.notify_one();
        thread_.join();
    }

    void run() noexcept
    {
        try {
            for (;;) {
                std::unique_lock<std::mutex> lock(mutex_);
                ready_.wait(lock, [this] { return stopping_ || pending_; });
                if (!pending_)
                    return;
                const auto next = *pending_;
                pending_.reset();
                lock.unlock();
                render_(next);
            }
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex_);
            failure_ = std::current_exception();
        }
    }

    V4L2Capture& camera_;
    const bool async_;
    Render render_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::optional<PreviewFrame> pending_;
    std::vector<uint32_t> returned_;
    std::exception_ptr failure_;
    std::atomic<Stage> stage_{Idle};
    std::array<uint32_t, StageCount> dropsDuring_{};
    uint32_t skipped_ = 0;
    bool stopping_ = false;
    std::thread thread_;
};
