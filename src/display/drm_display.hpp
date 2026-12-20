#pragma once

#include <cstdint>
#include <memory>
#include <string>

// 托管 DRM 线性缓冲与可选映射；所属 DRM 设备须保持打开。
struct FrameBuffer {
    explicit FrameBuffer(int card);
    ~FrameBuffer();
    FrameBuffer(const FrameBuffer&) = delete;
    FrameBuffer& operator=(const FrameBuffer&) = delete;

    void allocateLinear(uint32_t width, uint32_t height, uint32_t format);
    uint8_t* mapPixels() const;
    void clear();

    const int drm;
    uint32_t id = 0, handle = 0, pitch = 0, width = 0, height = 0, format = 0;
    uint64_t size = 0;
    uint8_t* pixels = nullptr;
};

using DisplayBuffer = std::shared_ptr<FrameBuffer>;

// 管理 DSI 模式、视频与透明图层，并在退出时恢复显示状态。
class DsiOutput {
public:
    explicit DsiOutput(const std::string& device);
    ~DsiOutput();
    int fd() const;
    uint32_t width() const;
    uint32_t height() const;
    uint32_t flipSequence() const;

    // 同步配置图层，首次显示时同时设置输出模式。
    void present(const DisplayBuffer& video, const DisplayBuffer& osd);
    // 异步提交后须等待翻页事件，再复用上一块显示缓冲。
    void submit(const DisplayBuffer& video, const DisplayBuffer& osd);
    void waitFlip();
    void restore();

private:
    struct State;
    std::unique_ptr<State> state_;
};
