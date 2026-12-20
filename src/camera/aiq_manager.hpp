#pragma once

#include <chrono>
#include <string>

class MediaController;
struct rk_aiq_sys_ctx_s;

// 托管 RKAIQ 的初始化、运行和退出，并确认启动后的 3A 状态。
class AiqManager {
public:
    static constexpr unsigned warmupFrames = 25;
    // 避免应用内 3A 与系统服务同时控制同一相机。
    static void checkExclusive();
    explicit AiqManager(MediaController& media);
    ~AiqManager();
    AiqManager(const AiqManager&) = delete;
    AiqManager& operator=(const AiqManager&) = delete;

    void streamStarted();
    // 仅对有效帧计数，预热期间定期检查 ISP 模块。
    void observeFrame();

private:
    bool ready() const;
    void mark(const char* stage);

    MediaController& media_;
    rk_aiq_sys_ctx_s* context_ = nullptr;
    std::string statusPath_;
    unsigned valid_ = 0;
    std::chrono::steady_clock::time_point last_;
};
