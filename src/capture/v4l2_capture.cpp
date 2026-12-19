#include "v4l2_capture.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <system_error>

#include <fcntl.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace {
constexpr auto captureType = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

int retryIoctl(int fd, unsigned long request, void* arg)
{
    int result;
    do {
        result = ioctl(fd, request, arg);
    } while (result < 0 && errno == EINTR);
    return result;
}

void checkedIoctl(int fd, unsigned long request, void* arg, const char* name)
{
    if (retryIoctl(fd, request, arg) < 0)
        throw std::system_error(errno, std::generic_category(), name);
}

v4l2_buffer makeBuffer(v4l2_plane& plane, uint32_t index = 0)
{
    // 使用多平面 API，当前 NV12 布局只占一个内存平面。
    v4l2_buffer buffer{};
    buffer.type = captureType;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.index = index;
    buffer.length = 1;
    buffer.m.planes = &plane;
    return buffer;
}
}

V4L2Capture::V4L2Capture(const CaptureConfig& config)
{
    fd_ = open(config.device.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd_ < 0)
        throw std::system_error(errno, std::generic_category(), config.device);

    try {
        v4l2_capability capabilities{};
        checkedIoctl(fd_, VIDIOC_QUERYCAP, &capabilities, "QUERYCAP");
        const auto flags = (capabilities.capabilities & V4L2_CAP_DEVICE_CAPS)
            ? capabilities.device_caps : capabilities.capabilities;
        if (!(flags & V4L2_CAP_VIDEO_CAPTURE_MPLANE) || !(flags & V4L2_CAP_STREAMING))
            throw std::runtime_error("Device requires multiplanar streaming capture");

        // 修改设备前保存格式和裁切，供退出时恢复。
        originalFormat_.type = captureType;
        checkedIoctl(fd_, VIDIOC_G_FMT, &originalFormat_, "G_FMT original");
        originalCrop_.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        originalCrop_.target = V4L2_SEL_TGT_CROP;
        hasOriginalCrop_ = retryIoctl(fd_, VIDIOC_G_SELECTION, &originalCrop_) == 0;
        if (config.useCrop && !hasOriginalCrop_)
            throw std::system_error(errno, std::generic_category(), "G_SELECTION original");

        auto actual = originalFormat_;
        actual.fmt.pix_mp.width = config.width;
        actual.fmt.pix_mp.height = config.height;
        actual.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
        for (auto& plane : actual.fmt.pix_mp.plane_fmt)
            plane = {};
        checkedIoctl(fd_, VIDIOC_S_FMT, &actual, "S_FMT");
        formatSet_ = true;
        // 读回并校验驱动最终采用的布局。
        checkedIoctl(fd_, VIDIOC_G_FMT, &actual, "G_FMT");
        const auto& image = actual.fmt.pix_mp;
        const auto& plane = image.plane_fmt[0];
        const uint64_t payload = uint64_t(plane.bytesperline) * image.height * 3 / 2;
        if (image.width != config.width || image.height != config.height ||
            image.pixelformat != V4L2_PIX_FMT_NV12 || image.num_planes != 1 ||
            (image.width | image.height | plane.bytesperline) % 2 ||
            plane.bytesperline < image.width || payload != plane.sizeimage)
            throw std::runtime_error("Unsupported NV12 layout returned by the driver");
        format_ = {image.width, image.height, plane.bytesperline, plane.sizeimage, image.colorspace,
                   image.ycbcr_enc, image.quantization, image.xfer_func};

        if (hasOriginalCrop_) {
            auto selection = originalCrop_;
            if (config.useCrop) {
                selection.r = config.crop;
            } else {
                // 未指定裁切时使用完整输入区域。
                selection.target = V4L2_SEL_TGT_CROP_BOUNDS;
                checkedIoctl(fd_, VIDIOC_G_SELECTION, &selection, "G_SELECTION bounds");
                selection.target = V4L2_SEL_TGT_CROP;
            }
            const auto requested = selection.r;
            checkedIoctl(fd_, VIDIOC_S_SELECTION, &selection, "S_SELECTION");
            checkedIoctl(fd_, VIDIOC_G_SELECTION, &selection, "G_SELECTION");
            crop_ = selection.r;
            if (crop_.left != requested.left || crop_.top != requested.top ||
                crop_.width != requested.width || crop_.height != requested.height)
                throw std::runtime_error("Driver adjusted the crop rectangle");
        }

        // 由驱动分配采集池，再为每个槽位导出 DMA-BUF。
        v4l2_requestbuffers request{};
        request.type = captureType;
        request.memory = V4L2_MEMORY_MMAP;
        request.count = config.bufferCount;
        checkedIoctl(fd_, VIDIOC_REQBUFS, &request, "REQBUFS");
        buffersAllocated_ = true;
        if (request.count < 2)
            throw std::runtime_error("Insufficient V4L2 buffers");

        buffers_.resize(request.count);
        for (uint32_t index = 0; index < request.count; ++index) {
            v4l2_plane memory{};
            auto buffer = makeBuffer(memory, index);
            checkedIoctl(fd_, VIDIOC_QUERYBUF, &buffer, "QUERYBUF");
            if (buffer.length != 1 || memory.length < format_.sizeImage)
                throw std::runtime_error("Unexpected capture buffer size");
            buffers_[index].length = memory.length;
            buffers_[index].offset = memory.m.mem_offset;
            v4l2_exportbuffer exported{};
            exported.type = captureType;
            exported.index = index;
            exported.flags = O_CLOEXEC | O_RDWR;
            checkedIoctl(fd_, VIDIOC_EXPBUF, &exported, "EXPBUF");
            buffers_[index].dmaFd = exported.fd;
        }
    } catch (...) {
        // 构造中途失败时析构函数不会运行，在此回收已申请的资源。
        try { close(); } catch (const std::exception& error) {
            std::fprintf(stderr, "%s\n", error.what());
        }
        throw;
    }
}

V4L2Capture::~V4L2Capture()
{
    try { close(); } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
    }
}

void V4L2Capture::queue(uint32_t index)
{
    v4l2_plane plane{};
    auto buffer = makeBuffer(plane, index);
    checkedIoctl(fd_, VIDIOC_QBUF, &buffer, "QBUF");
    buffers_[index].dequeued = false;
}

void V4L2Capture::start()
{
    if (fd_ < 0 || streaming_)
        throw std::logic_error("Invalid capture start state");
    // 开流前把所有槽位交给驱动，供 ISP 写入。
    for (uint32_t index = 0; index < buffers_.size(); ++index)
        queue(index);
    auto type = captureType;
    checkedIoctl(fd_, VIDIOC_STREAMON, &type, "STREAMON");
    streaming_ = true;
}

DequeueResult V4L2Capture::dequeue(CameraFrame& frame, int timeoutMs)
{
    // 先等设备可读，再从非阻塞队列取出一帧。
    pollfd event{fd_, POLLIN, 0};
    const int ready = poll(&event, 1, timeoutMs);
    if (ready == 0)
        return DequeueResult::Timeout;
    if (ready < 0 && errno == EINTR)
        return DequeueResult::Again;
    if (ready < 0)
        throw std::system_error(errno, std::generic_category(), "poll");
    if (!(event.revents & POLLIN) || (event.revents & (POLLNVAL | POLLHUP)))
        throw std::runtime_error("Unexpected capture poll event");

    v4l2_plane plane{};
    auto buffer = makeBuffer(plane);
    if (ioctl(fd_, VIDIOC_DQBUF, &buffer) < 0) {
        if (errno == EINTR || errno == EAGAIN)
            return DequeueResult::Again;
        throw std::system_error(errno, std::generic_category(), "DQBUF");
    }
    if (buffer.index >= buffers_.size() || buffers_[buffer.index].dequeued)
        throw std::runtime_error("Invalid DQBUF buffer index");
    auto& memory = buffers_[buffer.index];
    memory.dequeued = true;
    if (buffer.length != 1 || plane.bytesused > memory.length ||
        plane.data_offset > plane.bytesused ||
        (!(buffer.flags & V4L2_BUF_FLAG_ERROR) && plane.bytesused - plane.data_offset != format_.sizeImage))
        throw std::runtime_error("Invalid DQBUF payload");

    // Y 从 data_offset 开始，UV 紧跟 stride × height 字节的 Y 数据。
    frame = {buffer.index, buffer.sequence,
             uint64_t(buffer.timestamp.tv_sec) * 1000000 + uint64_t(buffer.timestamp.tv_usec),
             buffer.flags, memory.dmaFd, memory.length, plane.bytesused,
             {{plane.data_offset, plane.data_offset + format_.stride * format_.height}}};
    return DequeueResult::FrameReady;
}

void V4L2Capture::requeue(uint32_t index)
{
    if (index >= buffers_.size() || !buffers_[index].dequeued)
        throw std::logic_error("Buffer is not owned by the caller");
    queue(index);
}

void V4L2Capture::copyNv12Crop(const CameraFrame& frame, const v4l2_rect& crop,
                             std::vector<uint8_t>& pixels)
{
    auto& memory = buffers_.at(frame.index);
    if (!memory.dequeued || (frame.flags & V4L2_BUF_FLAG_ERROR))
        throw std::logic_error("Cannot copy this frame");
    const auto ySize = uint64_t(crop.width) * crop.height;
    if (crop.left < 0 || crop.top < 0 || !crop.width || !crop.height ||
        (crop.left | crop.top | crop.width | crop.height) % 2 ||
        uint64_t(crop.left) + crop.width > format_.width ||
        uint64_t(crop.top) + crop.height > format_.height || pixels.size() != ySize + ySize / 2)
        throw std::invalid_argument("Invalid NV12 copy rectangle or destination size");

    // 每个采集槽位只映射一次，CPU 读访问仍需 DMA-BUF 同步。
    if (!memory.mapped) {
        const auto* mapped = mmap(nullptr, memory.length, PROT_READ, MAP_SHARED, fd_, memory.offset);
        if (mapped == MAP_FAILED)
            throw std::system_error(errno, std::generic_category(), "Map capture buffer");
        memory.mapped = static_cast<const uint8_t*>(mapped);
    }
    dma_buf_sync sync{DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    checkedIoctl(memory.dmaFd, DMA_BUF_IOCTL_SYNC, &sync, "Sync CPU read start");
    const auto* y = memory.mapped + frame.offsets[0] + size_t(crop.top) * format_.stride + crop.left;
    const auto* uv = memory.mapped + frame.offsets[1] + size_t(crop.top / 2) * format_.stride + crop.left;
    for (uint32_t row = 0; row < crop.height; ++row)
        std::memcpy(pixels.data() + size_t(row) * crop.width, y + size_t(row) * format_.stride, crop.width);
    for (uint32_t row = 0; row < crop.height / 2; ++row)
        std::memcpy(pixels.data() + ySize + size_t(row) * crop.width,
                    uv + size_t(row) * format_.stride, crop.width);
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    checkedIoctl(memory.dmaFd, DMA_BUF_IOCTL_SYNC, &sync, "Sync CPU read end");
}

void V4L2Capture::saveFrame(const CameraFrame& frame, const std::string& path) const
{
    const auto& memory = buffers_.at(frame.index);
    if (!memory.dequeued || (frame.flags & V4L2_BUF_FLAG_ERROR))
        throw std::logic_error("Cannot save this frame");

    // 保存样帧时映射像素，并用 DMA-BUF 同步包住 CPU 读区间。
    const void* mapped = mmap(nullptr, memory.length, PROT_READ, MAP_SHARED, fd_, memory.offset);
    if (mapped == MAP_FAILED)
        throw std::system_error(errno, std::generic_category(), "mmap");
    dma_buf_sync sync{DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    int failure = 0;
    if (retryIoctl(memory.dmaFd, DMA_BUF_IOCTL_SYNC, &sync) < 0) {
        failure = errno;
    } else {
        // 独占创建样帧文件，写入失败时清理不完整的文件。
        const int output = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (output < 0) {
            failure = errno;
        } else {
            const auto* next = static_cast<const char*>(mapped) + frame.offsets[0];
            auto remaining = format_.sizeImage;
            while (remaining > 0) {
                const auto written = write(output, next, remaining);
                if (written < 0 && errno == EINTR)
                    continue;
                if (written <= 0) {
                    failure = written == 0 ? EIO : errno;
                    break;
                }
                next += written;
                remaining -= static_cast<uint32_t>(written);
            }
            if (::close(output) < 0 && !failure)
                failure = errno;
            if (failure)
                unlink(path.c_str());
        }
        sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
        if (retryIoctl(memory.dmaFd, DMA_BUF_IOCTL_SYNC, &sync) < 0 && !failure)
            failure = errno;
    }
    munmap(const_cast<void*>(mapped), memory.length);
    if (failure)
        throw std::system_error(failure, std::generic_category(), "Save " + path);
}

void V4L2Capture::stop()
{
    if (!streaming_)
        return;
    auto type = captureType;
    checkedIoctl(fd_, VIDIOC_STREAMOFF, &type, "STREAMOFF");
    streaming_ = false;
    for (auto& buffer : buffers_)
        buffer.dequeued = false;
}

void V4L2Capture::close()
{
    if (fd_ < 0)
        return;

    // 即使某一步失败，也继续释放其余资源，最后报告首个错误。
    int firstError = 0;
    const auto release = [&](unsigned long request, void* argument) {
        if (retryIoctl(fd_, request, argument) < 0 && !firstError)
            firstError = errno;
    };
    if (streaming_) {
        auto type = captureType;
        release(VIDIOC_STREAMOFF, &type);
    }
    for (const auto& buffer : buffers_) {
        if (buffer.mapped && munmap(const_cast<uint8_t*>(buffer.mapped), buffer.length) < 0 && !firstError)
            firstError = errno;
        if (buffer.dmaFd >= 0)
            ::close(buffer.dmaFd);
    }
    buffers_.clear();
    if (buffersAllocated_) {
        // REQBUFS(count=0) 释放队列，之后才能恢复格式。
        v4l2_requestbuffers request{};
        request.type = captureType;
        request.memory = V4L2_MEMORY_MMAP;
        release(VIDIOC_REQBUFS, &request);
    }
    if (formatSet_) {
        release(VIDIOC_S_FMT, &originalFormat_);
        if (hasOriginalCrop_)
            release(VIDIOC_S_SELECTION, &originalCrop_);
    }
    ::close(fd_);
    fd_ = -1;
    if (firstError)
        throw std::system_error(firstError, std::generic_category(), "Release or restore capture");
}
