#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <linux/videodev2.h>

// 应用请求的输出尺寸和 ISP 裁切。实际布局由驱动返回。
struct CaptureConfig {
    std::string device;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t bufferCount = 4;
    bool useCrop = false;
    v4l2_rect crop{};
};

// 整次采集会话共用的 NV12 布局。
struct CaptureFormat {
    uint32_t width;
    uint32_t height;
    uint32_t stride;    // 每行占用的字节数，含对齐填充。
    uint32_t sizeImage; // 一帧 Y 和 UV 数据的总字节数。
    uint32_t colorspace;
    uint32_t ycbcrEncoding;
    uint32_t quantization;
    uint32_t transferFunction;
};

// 一次 DQBUF 交付的帧描述，像素仍在驱动分配的缓冲中。
struct CameraFrame {
    uint32_t index;    // 缓冲槽位，跨帧复用。
    uint32_t sequence; // 驱动帧序号，用来统计序号缺口。
    uint64_t timestampUs;
    uint32_t flags;
    int dmaFd; // 借用采集模块的 fd，帧只能在归还前且流仍有效时访问。
    uint32_t length;
    uint32_t bytesUsed;
    std::array<uint32_t, 2> offsets; // 同一缓冲内 Y 和 UV 的字节偏移。
};

// Again 表示等待被中断或暂时无帧，调用方可继续取帧。
enum class DequeueResult { FrameReady, Again, Timeout, Stopped };

// 管理设备、缓冲队列、导出的 fd 和设备配置恢复。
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
    // 等待帧或停止事件；成功出队后由调用方负责归还槽位。
    DequeueResult dequeue(CameraFrame& frame, int timeoutMs, int stopEventFd);
    // 确认下游已读完后，才把槽位归还给驱动。
    void requeue(uint32_t index);
    // 目标需预分配为紧排 NV12 大小，复制时去除行尾填充。
    void copyNv12(const CameraFrame& frame, std::vector<uint8_t>& pixels);
    // 按驱动布局保存原始 NV12，包含 stride 对齐填充。
    void saveFrame(const CameraFrame& frame, const std::string& path) const;
    void close();

private:
    struct Buffer {
        int dmaFd = -1;
        uint32_t length = 0;
        uint32_t offset = 0; // 设备 mmap 偏移，与帧内平面偏移独立。
        bool dequeued = false;
        const uint8_t* mapped = nullptr;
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
