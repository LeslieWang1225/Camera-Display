#pragma once

#include <chrono>
#include <string>

class MediaController;
struct rk_aiq_sys_ctx_s;

class AiqManager {
public:
    static constexpr unsigned warmupFrames = 25;
    static void checkExclusive();
    explicit AiqManager(MediaController& media);
    ~AiqManager();
    AiqManager(const AiqManager&) = delete;
    AiqManager& operator=(const AiqManager&) = delete;

    void streamStarted();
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
