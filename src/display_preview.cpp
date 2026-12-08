#include "display_preview.hpp"
#include "v4l2_capture.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <memory>
#include <poll.h>
#include <stdexcept>
#include <system_error>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <rga/im2d.hpp>
#include <rga/rga.h>

namespace {
// 使用 DSI 面板的原生扫描坐标。
constexpr uint32_t panelWidth = 1080;
constexpr uint32_t panelHeight = 1920;
void check(bool success, const char* operation)
{
    if (!success)
        throw std::system_error(errno ? errno : EIO, std::generic_category(), operation);
}

// 用对象生命周期托管 fd。
struct File {
    explicit File(int fd) : value(fd) { check(value >= 0, "open file"); }
    ~File() { close(value); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    int value;
};

// 注册 framebuffer 布局，并托管对应的 DRM 缓冲句柄。
struct FrameBuffer {
    explicit FrameBuffer(int card) : drm(card) {}
    ~FrameBuffer()
    {
        if (pixels)
            munmap(pixels, size);
        if (id && drmModeRmFB(drm, id) != 0)
            std::perror("Remove DRM framebuffer");
        if (handle) {
            if (imported) {
                drm_gem_close object{};
                object.handle = handle;
                drmIoctl(drm, DRM_IOCTL_GEM_CLOSE, &object);
            } else {
                drm_mode_destroy_dumb object{};
                object.handle = handle;
                drmIoctl(drm, DRM_IOCTL_MODE_DESTROY_DUMB, &object);
            }
        }
    }
    FrameBuffer(const FrameBuffer&) = delete;
    FrameBuffer& operator=(const FrameBuffer&) = delete;

    void importNv12(const CaptureFormat& format, const CameraFrame& frame)
    {
        check(drmPrimeFDToHandle(drm, frame.dmaFd, &handle) == 0, "Import camera DMA-BUF");
        imported = true;
        // NV12 的 Y 和 UV 共用句柄，靠各自的偏移定位。
        const uint32_t handles[4] = {handle, handle};
        const uint32_t pitches[4] = {format.stride, format.stride};
        const uint32_t offsets[4] = {frame.offsets[0], frame.offsets[1]};
        check(drmModeAddFB2(drm, format.width, format.height, DRM_FORMAT_NV12,
                            handles, pitches, offsets, &id, 0) == 0, "NV12 ADDFB2");
    }

    void allocateRgb()
    {
        // 由 DRM 分配线性显示缓冲，行跨度以返回的 pitch 为准。
        drm_mode_create_dumb dumb{};
        dumb.width = panelWidth;
        dumb.height = panelHeight;
        dumb.bpp = 32;
        check(drmIoctl(drm, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) == 0, "CREATE_DUMB");
        handle = dumb.handle;
        pitch = dumb.pitch;
        size = dumb.size;
        const uint32_t handles[4] = {handle};
        const uint32_t pitches[4] = {pitch};
        const uint32_t offsets[4] = {};
        check(drmModeAddFB2(drm, panelWidth, panelHeight, DRM_FORMAT_XRGB8888,
                            handles, pitches, offsets, &id, 0) == 0, "RGB ADDFB2");
    }

    uint8_t* mapPixels() const
    {
        drm_mode_map_dumb map{};
        map.handle = handle;
        check(drmIoctl(drm, DRM_IOCTL_MODE_MAP_DUMB, &map) == 0, "MAP_DUMB");
        auto* mapped = mmap(nullptr, size, PROT_WRITE, MAP_SHARED, drm, map.offset);
        check(mapped != MAP_FAILED, "Map DRM buffer");
        return static_cast<uint8_t*>(mapped);
    }

    void clear()
    {
        // 只在直显需要建立黑色背景时清零一次。
        auto* mapped = mapPixels();
        std::memset(mapped, 0, size);
        munmap(mapped, size);
    }

    const int drm;
    uint32_t id = 0;
    uint32_t handle = 0;
    uint32_t pitch = 0;
    uint64_t size = 0;
    bool imported = false;
    uint8_t* pixels = nullptr;
};

// 属性 ID 由驱动分配，提交前按名称查找。
uint32_t propertyId(int drm, const drmModeObjectProperties& properties, const char* name,
                    uint64_t* value = nullptr)
{
    for (uint32_t index = 0; index < properties.count_props; ++index) {
        std::unique_ptr<drmModePropertyRes, decltype(&drmModeFreeProperty)> property(
            drmModeGetProperty(drm, properties.props[index]), drmModeFreeProperty);
        if (property && std::strcmp(property->name, name) == 0) {
            if (value)
                *value = properties.prop_values[index];
            return property->prop_id;
        }
    }
    throw std::runtime_error(std::string("Missing DRM property: ") + name);
}

// 管理 DSI 显示模式、图层、翻页和退出恢复。
class DsiOutput {
public:
    explicit DsiOutput(const std::string& device)
        : card_(open(device.c_str(), O_RDWR | O_CLOEXEC)), background_(card_.value)
    {
        check(drmSetMaster(card_.value) == 0, "DRM master");
        check(drmSetClientCap(card_.value, DRM_CLIENT_CAP_ATOMIC, 1) == 0, "Atomic DRM capability");
        std::unique_ptr<drmModeRes, decltype(&drmModeFreeResources)> resources(
            drmModeGetResources(card_.value), drmModeFreeResources);
        check(resources != nullptr, "DRM resources");
        // 从已连接的 DSI 找到原生模式，再经 encoder 定位 CRTC。
        for (int i = 0; i < resources->count_connectors; ++i) {
            std::unique_ptr<drmModeConnector, decltype(&drmModeFreeConnector)> connector(
                drmModeGetConnector(card_.value, resources->connectors[i]), drmModeFreeConnector);
            if (!connector || connector->connector_type != DRM_MODE_CONNECTOR_DSI ||
                connector->connection != DRM_MODE_CONNECTED || !connector->count_encoders || !connector->count_modes)
                continue;
            const auto* selected = std::find_if(connector->modes, connector->modes + connector->count_modes,
                [](const drmModeModeInfo& mode) {
                    return mode.hdisplay == panelWidth && mode.vdisplay == panelHeight;
                });
            if (selected == connector->modes + connector->count_modes)
                continue;
            const auto encoderId = connector->encoder_id ? connector->encoder_id : connector->encoders[0];
            std::unique_ptr<drmModeEncoder, decltype(&drmModeFreeEncoder)> encoder(
                drmModeGetEncoder(card_.value, encoderId), drmModeFreeEncoder);
            if (!encoder || !encoder->possible_crtcs)
                continue;
            connector_ = connector->connector_id;
            mode_ = *selected;
            // possible_crtcs 的位号对应资源数组下标。
            crtc_ = encoder->crtc_id ? encoder->crtc_id : resources->crtcs[__builtin_ctz(encoder->possible_crtcs)];
            const auto* found = std::find(resources->crtcs, resources->crtcs + resources->count_crtcs, crtc_);
            crtcIndex_ = static_cast<unsigned>(found - resources->crtcs);
            break;
        }
        if (!crtc_ || crtcIndex_ >= static_cast<unsigned>(resources->count_crtcs))
            throw std::runtime_error("No DSI CRTC supports native 1080x1920");
        std::unique_ptr<drmModeCrtc, decltype(&drmModeFreeCrtc)> previous(
            drmModeGetCrtc(card_.value, crtc_), drmModeFreeCrtc);
        check(previous != nullptr, "Get current CRTC");
        previous_ = *previous;
    }

    ~DsiOutput()
    {
        try { clear(); } catch (const std::exception& error) {
            std::fprintf(stderr, "%s\n", error.what());
        }
    }

    int fd() const { return card_.value; }

    void presentNv12(uint32_t fb)
    {
        // 若 CRTC 尚未运行在目标模式，先用背景建立扫描时序。
        if (!previous_.mode_valid || previous_.width != panelWidth || previous_.height != panelHeight) {
            background_.allocateRgb();
            background_.clear();
            setMode(background_.id);
        }
        selectNv12Plane();
        setPlane(fb, V4L2_COLORSPACE_JPEG);
        activePlane_ = true;
        std::printf("NV12 framebuffer=%u plane=%u color_space=BT.601-full\n", fb, plane_);
    }

    void presentRgb(uint32_t fb)
    {
        setMode(fb);
        std::printf("XR24 framebuffer=%u primary scanout\n", fb);
    }

    void flipNv12(uint32_t fb)
    {
        // 首帧已设定图层位置和大小，后续只更新 FB_ID。
        std::unique_ptr<drmModeAtomicReq, decltype(&drmModeAtomicFree)> request(
            drmModeAtomicAlloc(), drmModeAtomicFree);
        check(activePlane_ && request, "Allocate overlay flip");
        check(drmModeAtomicAddProperty(request.get(), plane_, planeFbProperty_, fb) >= 0, "Set overlay FB_ID");
        flipDone_ = false;
        check(drmModeAtomicCommit(card_.value, request.get(),
              DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK, &flipDone_) == 0, "Submit overlay flip");
        waitFlip(flipDone_);
    }

    void flipRgb(uint32_t fb)
    {
        // RGB 在主平面上使用 legacy page flip。
        flipDone_ = false;
        check(drmModePageFlip(card_.value, crtc_, fb, DRM_MODE_PAGE_FLIP_EVENT, &flipDone_) == 0,
              "Submit RGB page flip");
        waitFlip(flipDone_);
    }

    void waitVBlank() const
    {
        // 首帧设定显示模式后，等待一次垂直消隐。
        drmVBlank event{};
        event.request.type = static_cast<drmVBlankSeqType>(DRM_VBLANK_RELATIVE |
            (crtcIndex_ << DRM_VBLANK_HIGH_CRTC_SHIFT));
        event.request.sequence = 1;
        check(drmWaitVBlank(card_.value, &event) == 0, "DSI vblank");
        std::printf("DSI connector=%u CRTC=%u scanout=%ux%u vblank=%u\n",
                    connector_, crtc_, mode_.hdisplay, mode_.vdisplay, event.reply.sequence);
    }

    void clear()
    {
        // 先解绑相机图层，再恢复进入预览前的显示状态。
        if (activePlane_) {
            setPlane(0, oldColor_);
            activePlane_ = false;
        }
        if (modeChanged_) {
            const auto status = previous_.mode_valid && previous_.buffer_id
                ? drmModeSetCrtc(card_.value, crtc_, previous_.buffer_id, previous_.x, previous_.y,
                                 &connector_, 1, &previous_.mode)
                : drmModeSetCrtc(card_.value, crtc_, 0, 0, 0, nullptr, 0, nullptr);
            check(status == 0, "Restore DSI CRTC");
            modeChanged_ = false;
        }
    }

private:
    void waitFlip(bool& done) const
    {
        // 读取 DRM 事件后，由 libdrm 回调确认翻页完成。
        drmEventContext event{};
        event.version = 2;
        event.page_flip_handler = [](int, unsigned, unsigned, unsigned, void* data) {
            *static_cast<bool*>(data) = true;
        };
        using Clock = std::chrono::steady_clock;
        const auto deadline = Clock::now() + std::chrono::seconds(2);
        while (!done) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - Clock::now()).count();
            if (remaining <= 0)
                throw std::runtime_error("Timed out waiting for display flip");
            pollfd pending{card_.value, POLLIN, 0};
            const int ready = poll(&pending, 1, static_cast<int>(remaining));
            if (ready < 0 && errno == EINTR)
                continue;
            if (ready == 0)
                throw std::runtime_error("Timed out waiting for display flip");
            check(ready == 1 && (pending.revents & POLLIN), "Wait for display event");
            check(drmHandleEvent(card_.value, &event) == 0, "Read display event");
        }
    }

    void setMode(uint32_t fb)
    {
        check(drmModeSetCrtc(card_.value, crtc_, fb, 0, 0, &connector_, 1, &mode_) == 0, "DSI MODESET");
        modeChanged_ = true;
    }

    void selectNv12Plane()
    {
        // 查找可绑定当前 CRTC、支持 NV12 且空闲的 overlay。
        std::unique_ptr<drmModePlaneRes, decltype(&drmModeFreePlaneResources)> planes(
            drmModeGetPlaneResources(card_.value), drmModeFreePlaneResources);
        check(planes != nullptr, "DRM planes");
        for (uint32_t index = 0; index < planes->count_planes; ++index) {
            std::unique_ptr<drmModePlane, decltype(&drmModeFreePlane)> plane(
                drmModeGetPlane(card_.value, planes->planes[index]), drmModeFreePlane);
            if (!plane || plane->crtc_id || !(plane->possible_crtcs & (1U << crtcIndex_)) ||
                std::find(plane->formats, plane->formats + plane->count_formats, DRM_FORMAT_NV12)
                    == plane->formats + plane->count_formats)
                continue;
            std::unique_ptr<drmModeObjectProperties, decltype(&drmModeFreeObjectProperties)> properties(
                drmModeObjectGetProperties(card_.value, plane->plane_id, DRM_MODE_OBJECT_PLANE),
                drmModeFreeObjectProperties);
            check(properties != nullptr, "DRM plane properties");
            uint64_t type = 0;
            propertyId(card_.value, *properties, "type", &type);
            if (type != DRM_PLANE_TYPE_OVERLAY)
                continue;
            plane_ = plane->plane_id;
            planeFbProperty_ = propertyId(card_.value, *properties, "FB_ID");
            propertyId(card_.value, *properties, "COLOR_SPACE", &oldColor_);
            return;
        }
        throw std::runtime_error("No free NV12 overlay can drive DSI");
    }

    void setPlane(uint32_t fb, uint64_t color)
    {
        std::unique_ptr<drmModeAtomicReq, decltype(&drmModeAtomicFree)> request(
            drmModeAtomicAlloc(), drmModeAtomicFree);
        std::unique_ptr<drmModeObjectProperties, decltype(&drmModeFreeObjectProperties)> properties(
            drmModeObjectGetProperties(card_.value, plane_, DRM_MODE_OBJECT_PLANE),
            drmModeFreeObjectProperties);
        check(request && properties, "Allocate DRM atomic request");
        const auto add = [&](const char* name, uint64_t value) {
            const auto property = propertyId(card_.value, *properties, name);
            check(drmModeAtomicAddProperty(request.get(), plane_, property, value) >= 0, name);
        };
        add("FB_ID", fb);
        add("CRTC_ID", fb ? crtc_ : 0);
        add("COLOR_SPACE", color);
        if (fb) {
            // 源矩形使用 16.16 定点坐标，屏幕目标矩形使用像素。
            add("SRC_X", 0);
            add("SRC_Y", 0);
            add("SRC_W", panelWidth << 16);
            add("SRC_H", panelHeight << 16);
            add("CRTC_X", 0);
            add("CRTC_Y", 0);
            add("CRTC_W", panelWidth);
            add("CRTC_H", panelHeight);
        }
        check(drmModeAtomicCommit(card_.value, request.get(), 0, nullptr) == 0, "Commit NV12 overlay");
    }

    File card_;
    FrameBuffer background_;
    drmModeCrtc previous_{};
    drmModeModeInfo mode_{};
    uint32_t connector_ = 0, crtc_ = 0, plane_ = 0, planeFbProperty_ = 0;
    unsigned crtcIndex_ = 0;
    uint64_t oldColor_ = 0;
    bool modeChanged_ = false, activePlane_ = false;
    bool flipDone_ = false;
};

struct RgaHandle {
    explicit RgaHandle(rga_buffer_handle_t imported) : value(imported) { check(value != 0, "RGA import"); }
    ~RgaHandle() { releasebuffer_handle(value); }
    rga_buffer_handle_t value;
};

// 缓存输入和输出的 RGA 导入句柄，并同步提交硬件处理。
class RgaProcessor {
public:
    explicit RgaProcessor(std::size_t bufferCount) : sources_(bufferCount) {}

    void render(const CaptureFormat& format, const CameraFrame& frame,
                const FrameBuffer& target, unsigned targetIndex, const v4l2_rect& region)
    {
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
            int fd = -1;
            check(drmPrimeHandleToFD(target.drm, target.handle, DRM_CLOEXEC | DRM_RDWR, &fd) == 0,
                  "RGB PRIME export");
            output.fd.reset(new File(fd));
            // DRM pitch 以字节计，RGA 的 RGB 行跨度以像素计。
            output.handle.reset(new RgaHandle(importbuffer_fd(
                fd, target.pitch / 4, panelHeight, RK_FORMAT_BGRX_8888)));
        }
        auto source = wrapbuffer_handle(input->value, format.width, format.height,
                                        RK_FORMAT_YCbCr_420_SP, format.stride, format.height);
        auto destination = wrapbuffer_handle(output.handle->value, panelWidth, panelHeight,
                                             RK_FORMAT_BGRX_8888, target.pitch / 4, panelHeight);
        destination.color_space_mode = IM_YUV_TO_RGB_BT601_FULL;
        const im_rect crop{region.left, region.top, static_cast<int>(region.width), static_cast<int>(region.height)};
        const im_rect full{0, 0, panelWidth, panelHeight};
        // 一次硬件调用完成裁切、缩放和转色，返回后源帧可归还。
        const auto result = improcess(source, destination, {}, crop, full, {}, IM_SYNC);
        if (result != IM_STATUS_SUCCESS)
            throw std::runtime_error(std::string("RGA improcess: ") + imStrError(result));
    }

private:
    struct Target {
        std::unique_ptr<File> fd;
        std::unique_ptr<RgaHandle> handle;
    };

    std::vector<std::unique_ptr<RgaHandle>> sources_;
    std::array<Target, 2> targets_;
};

void scaleNv12ToXrgb(const std::vector<uint8_t>& source, const v4l2_rect& crop,
                     uint8_t* target, uint32_t pitch)
{
    const auto* chroma = source.data() + size_t(crop.width) * crop.height;
    std::array<uint32_t, panelWidth> columns;
    for (uint32_t x = 0; x < panelWidth; ++x)
        columns[x] = (2 * x + 1) * crop.width / (2 * panelWidth);

    const auto channel = [](int value) {
        return static_cast<uint8_t>(std::clamp((value + 128) / 256, 0, 255));
    };
    for (uint32_t y = 0; y < panelHeight; ++y) {
        const auto sourceY = (2 * y + 1) * crop.height / (2 * panelHeight);
        const auto* lumaRow = source.data() + size_t(sourceY) * crop.width;
        const auto* chromaRow = chroma + size_t(sourceY / 2) * crop.width;
        auto* output = target + size_t(y) * pitch;
        for (const auto sourceX : columns) {
            // 最近邻缩放并按 BT.601 全范围转色。XRGB8888 按小端字节序写入。
            const int luma = lumaRow[sourceX] * 256;
            const auto uv = sourceX & ~1u;
            const int cb = chromaRow[uv] - 128;
            const int cr = chromaRow[uv + 1] - 128;
            output[0] = channel(luma + 454 * cb);
            output[1] = channel(luma - 88 * cb - 183 * cr);
            output[2] = channel(luma + 359 * cr);
            output[3] = 0;
            output += 4;
        }
    }
}

CameraFrame captureFrame(V4L2Capture& camera, const volatile std::sig_atomic_t& stopRequested)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    unsigned valid = 0;
    while (!stopRequested && std::chrono::steady_clock::now() < deadline) {
        CameraFrame frame{};
        if (camera.dequeue(frame, 250) != DequeueResult::FrameReady)
            continue;
        // 等待 25 个有效帧，给自动曝光等 3A 算法留出稳定时间。
        if (!(frame.flags & V4L2_BUF_FLAG_ERROR) && ++valid >= 25)
            return frame;
        camera.requeue(frame.index);
    }
    throw std::runtime_error("Timed out waiting for a valid camera frame");
}

CaptureConfig captureConfig(const PreviewConfig& preview)
{
    const bool direct = preview.path == PreviewPath::Nv12;
    const auto& crop = preview.crop;
    // 4:2:0 裁切需要偶数对齐，输出比例与 DSI 面板一致。
    if (preview.seconds < 1 || preview.seconds > 1800 || crop.left < 0 || crop.top < 0 ||
        crop.width == 0 || crop.height == 0 || (crop.left | crop.top | crop.width | crop.height) % 2 ||
        uint64_t(crop.left) + crop.width > 3840 || uint64_t(crop.top) + crop.height > 2160 ||
        uint64_t(crop.width) * panelHeight != uint64_t(crop.height) * panelWidth)
        throw std::invalid_argument("Preview requires an aligned 9:16 crop within 3840x2160 and a duration of 1..1800 s");
    CaptureConfig config;
    config.device = preview.device;
    // 直显由 ISP 裁切缩放，其余路径先采 4K 再处理。
    config.width = direct ? panelWidth : 3840;
    config.height = direct ? panelHeight : 2160;
    config.useCrop = direct;
    config.crop = preview.crop;
    return config;
}

} // 命名空间

namespace {
// 作用域退出时先解除扫描引用，再析构 framebuffer。
struct ResetScanout {
    explicit ResetScanout(DsiOutput& output) : output(output) {}
    ~ResetScanout()
    {
        try { output.clear(); } catch (const std::exception& error) {
            std::fprintf(stderr, "%s\n", error.what());
        }
    }
    DsiOutput& output;
};

} // 命名空间

void displayStream(const PreviewConfig& config, const volatile std::sig_atomic_t& stopRequested)
{
    using Clock = std::chrono::steady_clock;
    const bool direct = config.path == PreviewPath::Nv12;
    const bool rga = config.path == PreviewPath::Rga;
    V4L2Capture camera(captureConfig(config));
    DsiOutput display(config.drmDevice);
    uint32_t captured = 0, displayed = 0, flips = 0, errors = 0, timeouts = 0, previous = 0;
    uint64_t gaps = 0;
    double processingTime = 0, flipTime = 0;
    std::vector<double> flipSamples;
    auto start = Clock::now();
    {
        // 异常时先停扫描，再释放 framebuffer，最后销毁采集对象。
        std::vector<std::unique_ptr<FrameBuffer>> sources(camera.bufferCount());
        FrameBuffer rgbA(display.fd());
        FrameBuffer rgbB(display.fd());
        ResetScanout reset(display);
        std::unique_ptr<RgaProcessor> processor;
        std::vector<uint8_t> cpuCrop;
        if (!direct) {
            rgbA.allocateRgb();
            rgbB.allocateRgb();
            if (rga) {
                processor.reset(new RgaProcessor(camera.bufferCount()));
            } else {
                rgbA.pixels = rgbA.mapPixels();
                rgbB.pixels = rgbB.mapPixels();
                cpuCrop.resize(size_t(config.crop.width) * config.crop.height * 3 / 2);
            }
        }
        camera.start();
        auto frame = captureFrame(camera, stopRequested);
        // 预览统计从预热后的首帧开始。
        start = Clock::now();
        const auto deadline = start + std::chrono::seconds(config.seconds);
        uint32_t scanning = 0;
        const auto& format = camera.format();
        std::printf("mode=preview path=%s device=%s drm=%s crop=%d,%d,%u,%u\n",
                    direct ? "nv12" : (rga ? "rga" : "cpu"), config.device.c_str(), config.drmDevice.c_str(),
                    config.crop.left, config.crop.top, config.crop.width, config.crop.height);
        std::printf("Source NV12 %ux%u stride=%u Y=%u UV=%u buffers=%zu\n",
                    format.width, format.height, format.stride, frame.offsets[0], frame.offsets[1],
                    camera.bufferCount());
        while (true) {
            if (captured) {
                // 无符号差值兼容帧序号回绕，过滤异常的反向跳变。
                const auto step = frame.sequence - previous;
                if (step > 1 && step < (uint32_t(1) << 31))
                    gaps += step - 1;
            }
            previous = frame.sequence;
            ++captured;
            if (frame.flags & V4L2_BUF_FLAG_ERROR) {
                ++errors;
                camera.requeue(frame.index);
            } else {
                const bool first = displayed == 0;
                if (!direct) {
                    // 每轮只写当前未扫描的 RGB 缓冲。
                    auto& target = displayed % 2 ? rgbB : rgbA;
                    const auto processing = Clock::now();
                    if (rga) {
                        processor->render(format, frame, target, displayed % 2, config.crop);
                    } else {
                        camera.copyNv12Crop(frame, config.crop, cpuCrop);
                        scaleNv12ToXrgb(cpuCrop, config.crop, target.pixels, target.pitch);
                    }
                    processingTime += std::chrono::duration<double, std::milli>(Clock::now() - processing).count();
                    camera.requeue(frame.index);
                    const auto submitted = Clock::now();
                    if (first)
                        display.presentRgb(target.id);
                    else
                        display.flipRgb(target.id);
                    if (!first)
                        flipSamples.push_back(std::chrono::duration<double, std::milli>(
                            Clock::now() - submitted).count());
                } else {
                    // 同一采集槽位复用其已导入 DRM 的 framebuffer。
                    auto& source = sources[frame.index];
                    if (!source) {
                        source.reset(new FrameBuffer(display.fd()));
                        source->importNv12(format, frame);
                    }
                    const auto submitted = Clock::now();
                    if (first) {
                        display.presentNv12(source->id);
                    } else {
                        display.flipNv12(source->id);
                        flipSamples.push_back(std::chrono::duration<double, std::milli>(
                            Clock::now() - submitted).count());
                        camera.requeue(scanning); // 翻页完成后再归还旧采集槽位。
                    }
                    scanning = frame.index;
                }
                ++displayed;
                // 首帧直接建立扫描，后续帧才计为翻页事件。
                if (first)
                    display.waitVBlank();
                else
                    ++flips;
            }

            // 分段等待下一帧，以便及时响应退出信号并限制等待时长。
            bool ready = false;
            unsigned stalled = 0;
            while (!stopRequested && Clock::now() < deadline && !ready && stalled < 4) {
                const auto status = camera.dequeue(frame, 250);
                if (status == DequeueResult::Timeout && Clock::now() < deadline) {
                    ++stalled;
                    ++timeouts;
                }
                ready = status == DequeueResult::FrameReady;
            }
            if (!ready)
                break;
        }
        // 直显的最后一帧仍在扫描，先解绑显示再归还。
        display.clear();
        sources.clear();
        if (direct && displayed)
            camera.requeue(scanning);
    }
    const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    camera.close();
    // 翻页耗时从提交到完成事件，包含等待刷新的时间。
    for (const auto value : flipSamples)
        flipTime += value;
    std::sort(flipSamples.begin(), flipSamples.end());
    const auto p95 = flips ? flipSamples[(flipSamples.size() - 1) * 95 / 100] : 0;
    std::printf("captured=%u displayed=%u flip_done=%u gaps=%llu errors=%u timeouts=%u "
                "display_fps=%.2f rga_mean_ms=%.3f cpu_mean_ms=%.3f flip_mean_ms=%.3f flip_p95_ms=%.3f stopped=%s\n",
                captured, displayed, flips, static_cast<unsigned long long>(gaps), errors, timeouts,
                elapsed > 0 ? displayed / elapsed : 0, rga && displayed ? processingTime / displayed : 0,
                !direct && !rga && displayed ? processingTime / displayed : 0,
                flips ? flipTime / flips : 0, p95, stopRequested ? "signal" : "normal");
    std::puts("Display released; camera format restored");
    if (errors || timeouts || gaps || displayed == 0)
        throw std::runtime_error("Preview finished with capture errors, gaps or timeouts");
}
