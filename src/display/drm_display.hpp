#pragma once
#include "preview_osd.hpp"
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
