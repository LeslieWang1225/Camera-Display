#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <linux/videodev2.h>

struct CaptureConfig {
    std::string device = "/dev/video0";
    uint32_t width = 1920;
    uint32_t height = 1080;
    bool useCrop = false;
    v4l2_rect crop{};
};

struct CaptureFormat {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t sizeImage;
    uint32_t colorspace;
    uint32_t ycbcrEncoding;
    uint32_t quantization;
    uint32_t transferFunction;
};

struct CameraFrame {
    uint32_t index;
    uint32_t sequence;
    uint64_t timestampUs;
    uint32_t flags;
    int dmaFd; // QBUF 或停流后不得继续访问帧。
    uint32_t length;
    uint32_t bytesUsed;
    std::array<uint32_t, 2> offsets;
};

enum class DequeueResult { FrameReady, Again, Timeout };

class V4L2Capture {
public:
    explicit V4L2Capture(const CaptureConfig& config);
    ~V4L2Capture();
    V4L2Capture(const V4L2Capture&) = delete;
    V4L2Capture& operator=(const V4L2Capture&) = delete;

    const CaptureFormat& format() const { return format_; }
    const v4l2_rect& crop() const { return crop_; }
    std::size_t bufferCount() const { return buffers_.size(); }
    void start();
    DequeueResult dequeue(CameraFrame& frame, int timeoutMs);
    void requeue(uint32_t index);
    void saveFrame(const CameraFrame& frame, const std::string& path) const;
    void stop();
    void close();

private:
    struct Buffer {
        int dmaFd = -1;
        uint32_t length = 0;
        uint32_t offset = 0;
        bool dequeued = false;
    };

    void queue(uint32_t index);
    int fd_ = -1;
    bool formatSet_ = false;
    bool hasOriginalCrop_ = false;
    bool buffersAllocated_ = false;
    bool streaming_ = false;
    v4l2_format originalFormat_{};
    v4l2_selection originalCrop_{};
    CaptureFormat format_{};
    v4l2_rect crop_{};
    std::vector<Buffer> buffers_;
};
