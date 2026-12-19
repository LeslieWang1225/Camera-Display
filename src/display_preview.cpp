#include "display_preview.hpp"
#include "preview_osd.hpp"
#include "osd_worker.hpp"
#include "pipeline_profile.hpp"
#include "preview_worker.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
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

    void allocateLinear(uint32_t width = panelWidth, uint32_t height = panelHeight,
                     uint32_t format = DRM_FORMAT_XRGB8888)
    {
        // 由 DRM 分配线性显示缓冲，行跨度以返回的 pitch 为准。
        drm_mode_create_dumb dumb{};
        dumb.width = width;
        const bool nv12 = format == DRM_FORMAT_NV12;
        dumb.height = nv12 ? height + height / 2 : height;
        dumb.bpp = nv12 ? 8 : 32;
        check(drmIoctl(drm, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) == 0, "CREATE_DUMB");
        handle = dumb.handle;
        pitch = dumb.pitch;
        size = dumb.size;
        // NV12 两个分量共用一块缓冲，UV 紧随完整 Y 平面。
        if (size < uint64_t(pitch) * dumb.height || (nv12 && (pitch < width || pitch % 4)))
            throw std::runtime_error("Invalid DRM linear layout");
        const uint32_t handles[4] = {handle, nv12 ? handle : 0};
        const uint32_t pitches[4] = {pitch, nv12 ? pitch : 0};
        const uint32_t offsets[4] = {0, nv12 ? pitch * height : 0};
        check(drmModeAddFB2(drm, width, height, format,
                            handles, pitches, offsets, &id, 0) == 0, "Linear ADDFB2");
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
    DsiOutput(const std::string& device, const PreviewOsd& statusBar)
        : statusBar_(statusBar), card_(open(device.c_str(), O_RDWR | O_CLOEXEC)), background_(card_.value)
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

    void presentOverlay(uint32_t fb, bool nv12, uint32_t osd)
    {
        // 若 CRTC 尚未运行在目标模式，先用背景建立扫描时序。
        if (!previous_.mode_valid || previous_.width != panelWidth || previous_.height != panelHeight) {
            background_.allocateLinear();
            background_.clear();
            setMode(background_.id);
        }
        selectPlanes(nv12 ? DRM_FORMAT_NV12 : DRM_FORMAT_XRGB8888, osd != 0);
        setPlane(fb, osd);
        activePlane_ = true;
        std::printf("video_plane=%u osd_plane=%u framebuffer=%u color_space=%s\n",
                    plane_, osdPlane_, fb, nv12 ? "BT.601-full" : "RGB");
    }

    void presentRgb(uint32_t fb)
    {
        setMode(fb);
        std::printf("XR24 framebuffer=%u primary scanout\n", fb);
    }

    void flipOverlay(uint32_t fb, uint32_t osd, PipelineProfile& commit, PipelineProfile& wait,
                     PreviewWorker& worker)
    {
        // 首帧已设定图层位置和大小，后续只更新 FB_ID。
        std::unique_ptr<drmModeAtomicReq, decltype(&drmModeAtomicFree)> request(
            drmModeAtomicAlloc(), drmModeAtomicFree);
        check(activePlane_ && request, "Allocate overlay flip");
        check(drmModeAtomicAddProperty(request.get(), plane_, planeFbProperty_, fb) >= 0, "Set overlay FB_ID");
        if (osd)
            check(drmModeAtomicAddProperty(request.get(), osdPlane_, primary_[0].id, osd) >= 0, "Set OSD FB_ID");
        flipDone_ = false;
        worker.stage(PreviewWorker::Commit);
        const auto submitted = ProfileClock::now();
        check(drmModeAtomicCommit(card_.value, request.get(),
              DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK, this) == 0, "Submit overlay flip");
        const auto committed = ProfileClock::now();
        worker.stage(PreviewWorker::Wait);
        commit.add(profileMs(submitted, committed));
        waitFlip();
        worker.stage(PreviewWorker::Flip);
        wait.add(profileMs(committed, ProfileClock::now()));
    }

    void flipRgb(uint32_t fb)
    {
        // RGB 在主平面上使用 legacy page flip。
        flipDone_ = false;
        check(drmModePageFlip(card_.value, crtc_, fb, DRM_MODE_PAGE_FLIP_EVENT, this) == 0,
              "Submit RGB page flip");
        waitFlip();
    }

    uint32_t flipSequence() const { return flipSequence_; }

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
            setPlane(0, 0);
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
    void waitFlip()
    {
        // 读取 DRM 事件后，由 libdrm 回调确认翻页完成。
        drmEventContext event{};
        event.version = 2;
        event.page_flip_handler = [](int, unsigned sequence, unsigned, unsigned, void* data) {
            auto& display = *static_cast<DsiOutput*>(data);
            display.flipSequence_ = sequence;
            display.flipDone_ = true;
        };
        using Clock = std::chrono::steady_clock;
        const auto deadline = Clock::now() + std::chrono::seconds(2);
        while (!flipDone_) {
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

    void selectPlanes(uint32_t format, bool osd)
    {
        std::unique_ptr<drmModePlaneRes, decltype(&drmModeFreePlaneResources)> planes(
            drmModeGetPlaneResources(card_.value), drmModeFreePlaneResources);
        check(planes != nullptr, "DRM planes");
        for (uint32_t index = 0; index < planes->count_planes; ++index) {
            std::unique_ptr<drmModePlane, decltype(&drmModeFreePlane)> plane(
                drmModeGetPlane(card_.value, planes->planes[index]), drmModeFreePlane);
            if (!plane || !(plane->possible_crtcs & (1U << crtcIndex_)) ||
                (plane->crtc_id && plane->crtc_id != crtc_))
                continue;
            std::unique_ptr<drmModeObjectProperties, decltype(&drmModeFreeObjectProperties)> properties(
                drmModeObjectGetProperties(card_.value, plane->plane_id, DRM_MODE_OBJECT_PLANE),
                drmModeFreeObjectProperties);
            check(properties != nullptr, "DRM plane properties");
            uint64_t type = 0;
            propertyId(card_.value, *properties, "type", &type);
            const auto supports = [&](uint32_t fourcc) {
                const auto end = plane->formats + plane->count_formats;
                return std::find(plane->formats, end, fourcc) != end;
            };
            if (!plane_ && type == DRM_PLANE_TYPE_OVERLAY && !plane->crtc_id && supports(format)) {
                plane_ = plane->plane_id;
                planeFbProperty_ = propertyId(card_.value, *properties, "FB_ID");
                if (format == DRM_FORMAT_NV12)
                    colorProperty_ = propertyId(card_.value, *properties, "COLOR_SPACE", &oldColor_);
                if (osd)
                    propertyId(card_.value, *properties, "zpos", &videoZ_);
            } else if (osd && type == DRM_PLANE_TYPE_PRIMARY && supports(DRM_FORMAT_ARGB8888)) {
                osdPlane_ = plane->plane_id;
                for (auto& prop : primary_)
                    prop.id = propertyId(card_.value, *properties, prop.name, &prop.saved);
            }
        }
        if (!plane_ || (osd && !osdPlane_))
            throw std::runtime_error("DSI requires a free video overlay and ARGB primary for OSD");
    }

    void setPlane(uint32_t fb, uint32_t osd, bool restorePrimary = true)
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
        if (colorProperty_)
            add("COLOR_SPACE", fb ? uint64_t(V4L2_COLORSPACE_JPEG) : oldColor_);
        if (fb) {
            add("SRC_X", 0);
            add("SRC_Y", 0);
            add("SRC_W", panelWidth << 16);
            add("SRC_H", panelHeight << 16);
            add("CRTC_X", 0);
            add("CRTC_Y", 0);
            add("CRTC_W", panelWidth);
            add("CRTC_H", panelHeight);
        }
        if (osdPlane_) {
            const auto w = statusBar_.width, h = statusBar_.height;
            const auto left = w == panelWidth ? 0 : (w > h ? 24 : panelWidth - w - 24);
            const auto top = h == panelHeight ? 0u : 24u;
            const uint64_t values[] = {osd, crtc_, 0, 0, w << 16, h << 16,
                                       left, top, w, h, videoZ_ + 1};
            for (size_t i = 0; i < primary_.size(); ++i) {
                const auto& prop = primary_[i];
                const auto value = osd ? values[i] : (!restorePrimary && i < 2 ? 0 : prop.saved);
                check(drmModeAtomicAddProperty(request.get(), osdPlane_, prop.id, value) >= 0, prop.name);
            }
        }
        if (fb && osd)
            check(drmModeAtomicCommit(card_.value, request.get(), DRM_MODE_ATOMIC_TEST_ONLY, nullptr) == 0,
                  "Check DRM video and OSD planes");
        const auto result = drmModeAtomicCommit(card_.value, request.get(), 0, nullptr);
        // BSP 首次替换开机 Logo 后可能已销毁旧 framebuffer。
        if (result && (errno == ENOENT || errno == EINVAL) && !fb && osdPlane_ && restorePrimary && primary_[0].saved) {
            std::fprintf(stderr, "Could not restore original framebuffer, detaching OSD\n");
            return setPlane(0, 0, false);
        }
        check(result == 0, "Commit DRM planes");
    }

    struct Property {
        const char* name;
        uint32_t id = 0;
        uint64_t saved = 0;
    };
    std::array<Property, 11> primary_{{
        {"FB_ID"}, {"CRTC_ID"}, {"SRC_X"}, {"SRC_Y"}, {"SRC_W"}, {"SRC_H"},
        {"CRTC_X"}, {"CRTC_Y"}, {"CRTC_W"}, {"CRTC_H"}, {"zpos"}
    }};
    uint32_t osdPlane_ = 0, colorProperty_ = 0;
    uint64_t videoZ_ = 0;
    const PreviewOsd& statusBar_;
    File card_;
    FrameBuffer background_;
    drmModeCrtc previous_{};
    drmModeModeInfo mode_{};
    uint32_t connector_ = 0, crtc_ = 0, plane_ = 0, planeFbProperty_ = 0;
    unsigned crtcIndex_ = 0;
    uint64_t oldColor_ = 0;
    bool modeChanged_ = false, activePlane_ = false;
    bool flipDone_ = false;
    uint32_t flipSequence_ = 0;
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
                const FrameBuffer& target, unsigned targetIndex, const PreviewConfig& preview)
    {
        // RGA 按连续 NV12 的默认布局寻址，要求 Y 从 fd 的起点开始。
        if (frame.offsets[0] != 0 || frame.offsets[1] != format.stride * format.height)
            throw std::runtime_error("RGA requires contiguous NV12 at DMA-BUF offset zero");
        auto& input = sources_.at(frame.index);
        if (!input)
            input.reset(new RgaHandle(importbuffer_fd(frame.dmaFd, format.stride, format.height,
                                                     RK_FORMAT_YCbCr_420_SP)));
        const bool nv12 = preview.path == PreviewPath::Portrait;
        const int targetFormat = nv12 ? RK_FORMAT_YCbCr_420_SP : RK_FORMAT_BGRX_8888;
        const uint32_t stride = nv12 ? target.pitch : target.pitch / 4;
        auto& output = targets_.at(targetIndex);
        if (!output.handle) {
            // 将 DRM 目标导出给 RGA，RGA 直接写入待显示缓冲。
            int fd = -1;
            check(drmPrimeHandleToFD(target.drm, target.handle, DRM_CLOEXEC | DRM_RDWR, &fd) == 0,
                  "Display PRIME export");
            output.fd.reset(new File(fd));
            // DRM pitch 以字节计，RGA 的 RGB 行跨度以像素计。
            output.handle.reset(new RgaHandle(importbuffer_fd(
                fd, stride, panelHeight, targetFormat)));
        }
        auto source = wrapbuffer_handle(input->value, format.width, format.height,
                                        RK_FORMAT_YCbCr_420_SP, format.stride, format.height);
        auto destination = wrapbuffer_handle(output.handle->value, panelWidth, panelHeight,
                                             targetFormat, stride, panelHeight);
        if (!nv12)
            destination.color_space_mode = IM_YUV_TO_RGB_BT601_FULL;
        const auto& region = preview.crop;
        const bool portrait = preview.isPortrait();
        const im_rect crop = portrait
            ? im_rect{0, 0, static_cast<int>(format.width), static_cast<int>(format.height)}
            : im_rect{region.left, region.top, static_cast<int>(region.width), static_cast<int>(region.height)};
        const im_rect full{0, 0, panelWidth, panelHeight};
        // 固定机位下场景顶部在原图右侧，竖屏逆时针旋转 90°。
        const auto usage = IM_SYNC | (portrait ? IM_HAL_TRANSFORM_ROT_270 : 0);
        const auto result = improcess(source, destination, {}, crop, full, {}, usage);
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

struct CpuScaleMap {
    explicit CpuScaleMap(const v4l2_rect& crop)
    {
        for (uint32_t x = 0; x < panelWidth; ++x)
            columns[x] = (2 * x + 1) * crop.width / (2 * panelWidth);
        for (uint32_t y = 0; y < panelHeight; ++y)
            rows[y] = (2 * y + 1) * crop.height / (2 * panelHeight);
    }

    std::array<uint32_t, panelWidth> columns;
    std::array<uint32_t, panelHeight> rows;
};

void scaleNv12ToXrgb(const std::vector<uint8_t>& source, const v4l2_rect& crop,
                     const CpuScaleMap& scale, uint8_t* target, uint32_t pitch)
{
    const auto* chroma = source.data() + size_t(crop.width) * crop.height;

    const auto channel = [](int value) {
        return static_cast<uint8_t>(std::clamp((value + 128) / 256, 0, 255));
    };
    for (uint32_t y = 0; y < panelHeight; ++y) {
        const auto sourceY = scale.rows[y];
        const auto* lumaRow = source.data() + size_t(sourceY) * crop.width;
        const auto* chromaRow = chroma + size_t(sourceY / 2) * crop.width;
        auto* output = target + size_t(y) * pitch;
        for (const auto sourceX : scale.columns) {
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

CameraFrame captureFrame(V4L2Capture& camera, const std::atomic<bool>& stopRequested)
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
    if (preview.seconds < 1 || preview.seconds > 1800)
        throw std::invalid_argument("Preview duration must be 1..1800 s");
    CaptureConfig config;
    config.device = preview.device;
    // 竖屏由 ISP 全视野缩至 1080p，横屏沿用原采集配置。
    if (preview.isPortrait()) {
        config.width = panelHeight;
        config.height = panelWidth;
    } else {
        const auto& crop = preview.crop;
        if (crop.left < 0 || crop.top < 0 || !crop.width || !crop.height ||
            (crop.left | crop.top | crop.width | crop.height) % 2 ||
            uint64_t(crop.left) + crop.width > 3840 || uint64_t(crop.top) + crop.height > 2160 ||
            uint64_t(crop.width) * panelHeight != uint64_t(crop.height) * panelWidth)
            throw std::invalid_argument("Preview requires an aligned 9:16 crop within 3840x2160");
        config.width = direct ? panelWidth : 3840;
        config.height = direct ? panelHeight : 2160;
    }
    // 直显叠加时给首帧合成留一槽，异步再容纳待显示帧。
    if (preview.async)
        config.bufferCount = 6;
    else if (direct && preview.osd)
        config.bufferCount = 5;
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

void displayStream(const PreviewConfig& config, const std::atomic<bool>& stopRequested)
{
    using Clock = std::chrono::steady_clock;
    const bool direct = config.path == PreviewPath::Nv12;
    const bool portrait = config.isPortrait();
    const bool rotateNv12 = config.path == PreviewPath::Portrait;
    const bool rga = portrait || config.path == PreviewPath::Rga;
    V4L2Capture camera(captureConfig(config));
    const bool boxes = config.yolo && !(std::getenv("COURSE_PROFILE") && std::getenv("COURSE_PROFILE_NO_BOXES"));
    PipelineProfile queue, osdProfile, rgaProfile, commit, flipWait, endToEnd, service;
    PipelineProfile osdRedraw, osdReuse, redrawService, reuseService, resultToFlip;
    const bool asyncOsd = boxes && !(queue.enabled && std::getenv("COURSE_PROFILE_SYNC_OSD"));
    uint32_t previousFlip = 0, lastSkipped = 0, redrawDrops = 0, startupDrops = 0;
    uint32_t missedRedraw = 0, missedReuse = 0, invalidIntervals = 0;
    bool previousRedraw = false;
    PreviewOsd statusBar(direct ? "NV12" : (rga ? "RGA" : "CPU"), config.async, portrait, boxes);
    DsiOutput display(config.drmDevice, statusBar);
    uint32_t captured = 0, displayed = 0, flips = 0, errors = 0, timeouts = 0, previous = 0;
    uint64_t gaps = 0, firstTimestamp = 0, lastTimestamp = 0;
    uint32_t skipped = 0, osdUpdates = 0;
    double processingTime = 0, flipTime = 0;
    std::vector<double> flipSamples;
    auto start = Clock::now();
    {
        // 异常时先停扫描，再释放 framebuffer，最后销毁采集对象。
        std::vector<std::unique_ptr<FrameBuffer>> sources(camera.bufferCount());
        FrameBuffer targetA(display.fd());
        FrameBuffer targetB(display.fd());
        FrameBuffer osdA(display.fd()), osdB(display.fd()), osdC(display.fd());
        FrameBuffer* layers[] = {&osdA, &osdB, &osdC};
        std::array<Clock::time_point, 3> published{};
        if (config.osd) {
            for (int i = 0; i < (asyncOsd ? 3 : 2); ++i) {
                auto* buffer = layers[i];
                buffer->allocateLinear(statusBar.width, statusBar.height, DRM_FORMAT_ARGB8888);
                buffer->pixels = buffer->mapPixels();
            }
            statusBar.prepare(osdA.pixels, osdA.pitch);
        }
        ResetScanout reset(display);
        std::unique_ptr<RgaProcessor> processor;
        std::vector<uint8_t> cpuCrop;
        std::optional<CpuScaleMap> cpuScale;
        if (!direct) {
            const auto fourcc = rotateNv12 ? DRM_FORMAT_NV12 : DRM_FORMAT_XRGB8888;
            targetA.allocateLinear(panelWidth, panelHeight, fourcc);
            targetB.allocateLinear(panelWidth, panelHeight, fourcc);
            std::printf("target=%s pitch=%u bytes=%llu\n", rotateNv12 ? "NV12" : "XR24",
                        targetA.pitch, static_cast<unsigned long long>(targetA.size));
            if (rga) {
                processor.reset(new RgaProcessor(camera.bufferCount()));
            } else {
                targetA.pixels = targetA.mapPixels();
                targetB.pixels = targetB.mapPixels();
                cpuCrop.resize(size_t(config.crop.width) * config.crop.height * 3 / 2);
                cpuScale.emplace(config.crop);
            }
        }
        camera.start();
#ifdef COURSE_WITH_YOLO
        YoloDetector detector;
        if (config.yolo)
            detector.start();
#endif
        auto acquired = captureFrame(camera, stopRequested);
        // 预览统计从预热后的首帧开始。
        start = Clock::now();
        const auto deadline = start + std::chrono::seconds(config.seconds);
        uint32_t scanning = 0;
        const auto& format = camera.format();
        const auto& region = portrait ? camera.crop() : config.crop;
        std::printf("mode=preview path=%s device=%s drm=%s crop=%d,%d,%u,%u\n",
                    portrait ? (rotateNv12 ? "portrait" : "portrait-rgb") : (direct ? "nv12" : (rga ? "rga" : "cpu")),
                    config.device.c_str(), config.drmDevice.c_str(),
                    region.left, region.top, region.width, region.height);
        std::printf("Source NV12 %ux%u stride=%u Y=%u UV=%u buffers=%zu\n",
                    format.width, format.height, format.stride, acquired.offsets[0], acquired.offsets[1],
                    camera.bufferCount());
        std::printf("async=%d osd=%d\n", config.async, config.osd);
        auto dequeued = Clock::now();
        firstTimestamp = acquired.timestampUs;
        Detections results;
        const Detections emptyResults;
        // 绘制时才读取最新推理结果，视频线程只传统计快照。
        uint64_t boxCount = 0;
        uint32_t redraws = 0;
        auto drawOsd = [&](int slot, OsdWorker::Stats stats) {
            const auto begin = Clock::now();
#ifdef COURSE_WITH_YOLO
            if (config.yolo)
                detector.read(results);
#endif
            auto& layer = *layers[slot];
            const auto& input = boxes ? results : emptyResults;
            const bool updated = statusBar.update(layer.pixels, layer.pitch, stats.captured,
                                                  stats.displayed, stats.skipped, input);
            (updated ? osdRedraw : osdReuse).add(profileMs(begin, Clock::now()));
            if (updated) {
                published[slot] = input.published;
                boxCount += input.boxes.size();
                ++redraws;
            }
            return updated;
        };
        std::optional<OsdWorker> painter;
        if (asyncOsd)
            painter.emplace(drawOsd);
        PreviewWorker worker(camera, config.async, [&](const PreviewFrame& next) {
            const auto& frame = next.frame;
            const auto started = Clock::now();
            queue.add(profileMs(next.dequeued, started));
            if (queue.enabled) {
                // 两次取帧间的替换归到上一帧，含线程调度时间。
                if (!displayed)
                    startupDrops = next.skipped;
                else if (previousRedraw)
                    redrawDrops += next.skipped - lastSkipped;
                lastSkipped = next.skipped;
            }
            worker.stage(PreviewWorker::Osd);
            uint32_t fb = 0, osd = 0;
            int slot = -1;
            const OsdWorker::Stats stats{next.captured, displayed, next.skipped};
            if (painter) {
                painter->request(stats);
                // 首次配置图层必须提供已预绘的 framebuffer。
                if (!displayed)
                    slot = 0;
            } else if (config.osd) {
                const int target = osdUpdates % 2;
                if (drawOsd(target, stats))
                    slot = target;
            }
            osdProfile.add(profileMs(started, Clock::now()));
            worker.stage(PreviewWorker::Rga);
            if (!direct) {
                auto& target = displayed % 2 ? targetB : targetA;
                const auto processing = Clock::now();
                if (rga) {
                    processor->render(format, frame, target, displayed % 2, config);
                } else {
                    camera.copyNv12Crop(frame, config.crop, cpuCrop);
                    scaleNv12ToXrgb(cpuCrop, config.crop, *cpuScale, target.pixels, target.pitch);
                }
                processingTime += std::chrono::duration<double, std::milli>(Clock::now() - processing).count();
                if (rga)
                    rgaProfile.add(profileMs(processing, Clock::now()));
                worker.release(frame.index);
                fb = target.id;
            } else {
                auto& source = sources[frame.index];
                if (!source) {
                    source.reset(new FrameBuffer(display.fd()));
                    source->importNv12(format, frame);
                }
                fb = source->id;
            }

            // 等 RGA 完成后再取就绪图层，未完成时沿用当前扫描图层。
            if (painter && displayed)
                slot = painter->take();
            if (slot >= 0) {
                osd = layers[slot]->id;
                ++osdUpdates;
            }
            // 状态条和视频在同一次原子提交中更新。
            worker.stage(PreviewWorker::Flip);
            const bool overlay = direct || portrait || config.osd;
            if (!displayed) {
                if (overlay)
                    display.presentOverlay(fb, direct || rotateNv12, osd);
                else
                    display.presentRgb(fb);
                display.waitVBlank();
            } else {
                const auto submitted = Clock::now();
                if (overlay)
                    display.flipOverlay(fb, osd, commit, flipWait, worker);
                else
                    display.flipRgb(fb);
                flipSamples.push_back(std::chrono::duration<double, std::milli>(
                    Clock::now() - submitted).count());
                ++flips;
                if (direct)
                    worker.release(scanning);
            }
            scanning = frame.index;
            const auto finished = Clock::now();
            if (slot >= 0) {
                if (published[slot] != Clock::time_point{})
                    resultToFlip.add(profileMs(published[slot], finished));
                if (painter && displayed)
                    painter->flipped();
            }
            endToEnd.add(profileMs(next.dequeued, finished));
            const auto serviceMs = profileMs(started, finished);
            service.add(serviceMs);
            if (service.enabled) {
                previousRedraw = osd != 0;
                // 首帧为 modeset，第二次翻页起才有相邻事件可比较。
                if (displayed) {
                    (osd ? redrawService : reuseService).add(serviceMs);
                    const auto sequence = display.flipSequence();
                    if (flips > 1) {
                        const uint32_t delta = sequence - previousFlip;
                        if (!delta || delta >= (1u << 31))
                            ++invalidIntervals;
                        else
                            (osd ? missedRedraw : missedReuse) += delta - 1;
                    }
                    previousFlip = sequence;
                }
            }
            worker.stage(PreviewWorker::Idle);
            ++displayed;
        });
        while (true) {
            if (captured) {
                const auto step = acquired.sequence - previous;
                if (step > 1 && step < (uint32_t(1) << 31)) {
                    if (!gaps)
                        std::fprintf(stderr, "Capture gap after %u frames: sequence %u -> %u\n",
                                     captured, previous, acquired.sequence);
                    gaps += step - 1;
                }
            }
            previous = acquired.sequence;
            lastTimestamp = acquired.timestampUs;
            ++captured;
            if (acquired.flags & V4L2_BUF_FLAG_ERROR) {
                ++errors;
                camera.requeue(acquired.index);
            } else {
                worker.submit(acquired, captured, dequeued);
            }

            // 分段等待下一帧，以便及时响应退出信号并限制等待时长。
            bool ready = false;
            unsigned stalled = 0;
            while (!stopRequested && Clock::now() < deadline && !ready && stalled < 4) {
                worker.recycle(); // 取下一帧前归还显示线程已用完的槽位。
                const auto status = camera.dequeue(acquired, 250);
                if (status == DequeueResult::Timeout && Clock::now() < deadline) {
                    ++stalled;
                    ++timeouts;
                }
                ready = status == DequeueResult::FrameReady;
                if (ready)
                    dequeued = Clock::now();
            }
            if (!ready)
                break;
        }
        skipped = worker.finish();
        if (painter)
            painter->finish();
        if (endToEnd.enabled) {
            std::printf("profile osd async=%d draws=%u boxes_mean=%.2f\n",
                        asyncOsd, redraws, redraws ? double(boxCount) / redraws : 0);
            const auto& drops = worker.dropsDuring();
            std::printf("profile drops_at_replace idle=%u osd=%u rga=%u flip=%u boxes=%d\n",
                        drops[PreviewWorker::Idle], drops[PreviewWorker::Osd], drops[PreviewWorker::Rga],
                        drops[PreviewWorker::Flip] + drops[PreviewWorker::Commit] + drops[PreviewWorker::Wait], boxes);
            std::printf("profile flip_drops atomic=%u wait=%u other=%u\n",
                        drops[PreviewWorker::Commit], drops[PreviewWorker::Wait], drops[PreviewWorker::Flip]);
            std::printf("profile drops_by_previous_frame startup=%u redraw=%u reuse=%u\n",
                        startupDrops, redrawDrops, skipped - startupDrops - redrawDrops);
            std::printf("profile missed_vblanks redraw=%u reuse=%u invalid_intervals=%u\n",
                        missedRedraw, missedReuse, invalidIntervals);
        }
#ifdef COURSE_WITH_YOLO
        if (config.yolo)
            detector.finish();
#endif
        // 直显的最后一帧仍在扫描，先解绑显示再归还。
        display.clear();
        sources.clear();
        if (direct && displayed)
            camera.requeue(scanning);
    }
    const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    camera.close();
    queue.print("main_queue");
    osdProfile.print("main_osd");
    osdRedraw.print("main_osd_redraw");
    osdReuse.print("main_osd_reuse");
    resultToFlip.print("osd_result_to_flip");
    redrawService.print("main_worker_redraw");
    reuseService.print("main_worker_reuse");
    rgaProfile.print("main_rga_sync");
    commit.print("main_atomic_ioctl");
    flipWait.print("main_flip_event");
    service.print("main_worker");
    endToEnd.print("main_dqbuf_to_flip");
    // 翻页耗时从提交到完成事件，包含等待刷新的时间。
    for (const auto value : flipSamples)
        flipTime += value;
    std::sort(flipSamples.begin(), flipSamples.end());
    const auto p95 = flips ? flipSamples[(flipSamples.size() - 1) * 95 / 100] : 0;
    const double captureFps = lastTimestamp > firstTimestamp
        ? (captured - 1) * 1000000.0 / (lastTimestamp - firstTimestamp) : 0;
    std::printf("captured=%u displayed=%u flip_done=%u gaps=%llu errors=%u timeouts=%u "
                "skipped=%u osd_updates=%u capture_fps=%.2f display_fps=%.2f rga_mean_ms=%.3f "
                "cpu_mean_ms=%.3f flip_mean_ms=%.3f flip_p95_ms=%.3f stopped=%s\n",
                captured, displayed, flips, static_cast<unsigned long long>(gaps), errors, timeouts,
                skipped, osdUpdates, captureFps, elapsed > 0 ? displayed / elapsed : 0,
                rga && displayed ? processingTime / displayed : 0,
                !direct && !rga && displayed ? processingTime / displayed : 0,
                flips ? flipTime / flips : 0, p95, stopRequested ? "signal" : "normal");
    std::puts("Display released; camera format restored");
    if (captured != displayed + skipped + errors)
        throw std::runtime_error("Preview frame accounting mismatch");
    if (errors || timeouts || gaps || displayed == 0)
        throw std::runtime_error("Preview finished with capture errors, gaps or timeouts");
}
