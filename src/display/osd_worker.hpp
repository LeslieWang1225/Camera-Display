#pragma once

#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

// 只有显示线程提交和确认翻页，绘制线程只写空闲图层。
class OsdWorker {
public:
    struct Stats { uint32_t captured, displayed, skipped; };
    using Draw = std::function<bool(int, Stats)>;

    explicit OsdWorker(Draw draw) : draw_(std::move(draw)), thread_([this] { run(); }) {}
    ~OsdWorker() { stop(); }

    // 合并尚未绘制的请求，仅保留最新统计快照。
    void request(Stats stats)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (error_)
                std::rethrow_exception(error_);
            latest_ = stats;
            requested_ = true;
        }
        wake_.notify_one();
    }

    // 已提交的图层和当前扫描图层必须同时保护到翻页完成。
    int take()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_ = std::exchange(ready_, -1);
        return pending_;
    }

    void redraw()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            requested_ = true;
        }
        wake_.notify_one();
    }

    // 未提交的过期图层可立即释放，不改变当前扫描槽位。
    void discard()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_ = -1;
        }
        wake_.notify_one();
    }

    // 翻页确认后，新图层成为扫描槽，旧扫描槽才可再次写入。
    void flipped()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            scanning_ = std::exchange(pending_, -1);
        }
        wake_.notify_one();
    }

    void finish()
    {
        stop();
        if (error_)
            std::rethrow_exception(error_);
    }

private:
    // 绘制时避开扫描中、待翻页和已就绪的图层。
    int freeSlot() const
    {
        for (int i = 0; i < 3; ++i)
            if (i != scanning_ && i != pending_ && i != ready_)
                return i;
        return -1;
    }

    void run() noexcept
    {
        try {
            std::unique_lock<std::mutex> lock(mutex_);
            for (;;) {
                wake_.wait(lock, [this] { return stopping_ || (requested_ && freeSlot() >= 0); });
                if (stopping_)
                    return;
                const auto stats = latest_;
                requested_ = false;
                const int slot = freeSlot();
                // 绘制回调不持有调度锁，显示线程仍可确认翻页。
                lock.unlock();
                const bool updated = draw_(slot, stats);
                lock.lock();
                if (updated)
                    ready_ = slot;
            }
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex_);
            error_ = std::current_exception();
        }
    }

    void stop()
    {
        if (!thread_.joinable())
            return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_one();
        thread_.join();
    }

    Draw draw_;
    std::mutex mutex_;
    std::condition_variable wake_;
    Stats latest_{};
    bool requested_ = false, stopping_ = false;
    int scanning_ = 0, pending_ = -1, ready_ = -1;
    std::exception_ptr error_;
    std::thread thread_;
};
