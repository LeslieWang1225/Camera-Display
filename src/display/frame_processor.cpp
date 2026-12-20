#include "frame_processor.hpp"
#include "display_preview.hpp"
#include "preview_worker.hpp"
#include "capture/v4l2_capture.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <arm_neon.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <xf86drm.h>
#include <rga/im2d.hpp>
#include <rga/rga.h>
#include <stdexcept>
#include <unistd.h>

namespace {
// 旋转后宽高互换，双缓冲交替承担处理目标和显示扫描。
struct DoubleBuffer : FrameProcessor {
    DoubleBuffer(const DsiOutput& display, const CaptureFormat& input, bool map)
    {
        for (auto& buffer : buffers) {
            buffer = std::make_shared<FrameBuffer>(display.fd());
            buffer->allocateLinear(input.height, input.width, DRM_FORMAT_NV12);
            if (map) {
                buffer->pixels = buffer->mapPixels();
                // 开流前建立映射页，避免首帧集中缺页。
                std::memset(buffer->pixels, 0, buffer->size);
            }
        }
        std::printf("target=NV12 pitch=%u bytes=%llu\n",
                    buffers[0]->pitch, static_cast<unsigned long long>(buffers[0]->size));
    }

    std::array<DisplayBuffer, 2> buffers;
    unsigned next = 0;
};

struct RgaHandle {
    explicit RgaHandle(rga_buffer_handle_t imported) : value(imported)
    {
        if (!value) throw std::runtime_error("RGA import");
    }
    ~RgaHandle() { releasebuffer_handle(value); }
    rga_buffer_handle_t value;
};

class RgaProcessor final : public DoubleBuffer {
public:
    RgaProcessor(V4L2Capture& camera, DsiOutput& display)
        : DoubleBuffer(display, camera.format(), false), format(camera.format()), sources_(camera.bufferCount()) {}

    DisplayBuffer process(const CameraFrame& frame, PreviewWorker& worker) override
    {
        const auto targetIndex = next;
        next ^= 1;
        const auto& target = *buffers[targetIndex];
        const int panelWidth = target.width, panelHeight = target.height;
        // RGA 按连续 NV12 的默认布局寻址，要求 Y 从 fd 的起点开始。
        if (frame.offsets[0] != 0 || frame.offsets[1] != format.stride * format.height)
            throw std::runtime_error("RGA requires contiguous NV12 at DMA-BUF offset zero");
        auto& input = sources_.at(frame.index);
        if (!input)
            input.reset(new RgaHandle(importbuffer_fd(frame.dmaFd, format.stride, format.height,
                                                     RK_FORMAT_YCbCr_420_SP)));
        auto& output = targets_.at(targetIndex);
        if (!output.handle) {
            // 将 DRM 目标导出给 RGA，RGA 直接写入待显示缓冲。
            if (drmPrimeHandleToFD(target.drm, target.handle, DRM_CLOEXEC | DRM_RDWR, &output.fd))
                throw std::runtime_error("Display PRIME export");
            output.handle.reset(new RgaHandle(importbuffer_fd(
                output.fd, target.pitch, panelHeight, RK_FORMAT_YCbCr_420_SP)));
        }
        auto source = wrapbuffer_handle(input->value, format.width, format.height,
                                        RK_FORMAT_YCbCr_420_SP, format.stride, format.height);
        auto destination = wrapbuffer_handle(output.handle->value, panelWidth, panelHeight,
                                             RK_FORMAT_YCbCr_420_SP, target.pitch, panelHeight);
        const im_rect inputRect{0, 0, static_cast<int>(format.width), static_cast<int>(format.height)};
        const im_rect outputRect{0, 0, panelWidth, panelHeight};
        // 同步等待 RGA 完成后才能归还源槽位。
        const auto result = improcess(source, destination, {}, inputRect, outputRect, {},
                                      IM_SYNC | IM_HAL_TRANSFORM_ROT_270);
        if (result != IM_STATUS_SUCCESS)
            throw std::runtime_error(std::string("RGA improcess: ") + imStrError(result));
        worker.release(frame.index);
        return buffers[targetIndex];
    }

private:
    struct Target {
        int fd = -1;
        std::unique_ptr<RgaHandle> handle;
        ~Target()
        {
            handle.reset();
            if (fd >= 0) close(fd);
        }
    };
    const CaptureFormat& format;
    std::vector<std::unique_ptr<RgaHandle>> sources_;
    std::array<Target, 2> targets_;
};

// 与 RGA 的 ROT_270 一致。按 8 行分块转置，UV 每对作为一个像素。
template<unsigned bytes>
void rotatePlane(const uint8_t* src, unsigned width, unsigned height, uint8_t* dst, unsigned pitch)
{
    constexpr unsigned columns = 8 / bytes;
    uint8x8_t indices[columns];
    for (unsigned c = 0; c < columns; ++c) {
        uint8_t lanes[8];
        for (unsigned i = 0; i < 8; ++i)
            lanes[i] = (i / bytes) * 8 + c * bytes + i % bytes;
        indices[c] = vld1_u8(lanes);
    }
    for (unsigned x = 0; x < width; x += columns) {
        const auto count = std::min(columns, width - x);
        unsigned y = 0;
        if (count == columns) {
            for (; y + 8 <= height; y += 8) {
                const auto* input = src + (size_t(y) * width + x) * bytes;
                uint8x16x4_t tile;
                for (unsigned i = 0; i < 4; ++i) {
                    const auto* row = input + i * 2 * width * bytes;
                    tile.val[i] = vcombine_u8(vld1_u8(row), vld1_u8(row + width * bytes));
                }
                for (unsigned i = 0; i < columns; ++i) {
                    auto* out = dst + size_t(width - 1 - x - i) * pitch + y * bytes;
                    const auto lo = vqtbl4_u8(tile, indices[i]);
                    if constexpr (bytes == 2) {
                        // 八行色度共 16 字节，后四行从块内第 32 字节开始。
                        const auto hi = vqtbl4_u8(tile, vadd_u8(indices[i], vdup_n_u8(32)));
                        vst1q_u8(out, vcombine_u8(lo, hi));
                    } else {
                        vst1_u8(out, lo);
                    }
                }
            }
        }
        // 不足完整分块的边缘按像素复制。
        for (; y < height; ++y)
            for (unsigned i = 0; i < count; ++i)
                std::memcpy(dst + size_t(width - 1 - x - i) * pitch + y * bytes,
                            src + (size_t(y) * width + x + i) * bytes, bytes);
    }
}

class CpuProcessor final : public DoubleBuffer {
    V4L2Capture& camera;
    std::vector<uint8_t> pixels;

public:
    CpuProcessor(V4L2Capture& camera, DsiOutput& display)
        : DoubleBuffer(display, camera.format(), true), camera(camera),
          pixels(size_t(camera.format().width) * camera.format().height * 3 / 2) {}

    DisplayBuffer process(const CameraFrame& frame, PreviewWorker& worker) override
    {
        const auto& target = buffers[next];
        next ^= 1;
        const auto w = camera.format().width, h = camera.format().height;
        camera.copyNv12(frame, pixels);
        // 后续旋转只读私有副本，采集槽可提前归还。
        worker.release(frame.index);
        rotatePlane<1>(pixels.data(), w, h, target->pixels, target->pitch);
        rotatePlane<2>(pixels.data() + size_t(w) * h, w / 2, h / 2,
                       target->pixels + size_t(target->pitch) * w, target->pitch);
        return target;
    }
};
}

std::unique_ptr<FrameProcessor> FrameProcessor::create(const PreviewConfig& config,
                                                        V4L2Capture& camera, DsiOutput& display)
{
    // 根据预览参数选择硬件旋转或 CPU 旋转，实现共用显示接口。
    switch (config.path) {
    case PreviewPath::Rga: return std::make_unique<RgaProcessor>(camera, display);
    case PreviewPath::Cpu: return std::make_unique<CpuProcessor>(camera, display);
    }
    throw std::invalid_argument("Unknown preview path");
}
