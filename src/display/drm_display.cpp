#include "drm_display.hpp"
#include <linux/videodev2.h>

#include <map>
#include <algorithm>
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

using Request = std::unique_ptr<drmModeAtomicReq, decltype(&drmModeAtomicFree)>;

Request request()
{
    Request req(drmModeAtomicAlloc(), drmModeAtomicFree);
    check(bool(req), "Allocate atomic request");
    return req;
}

struct Property {
    uint32_t id = 0;
    uint64_t saved = 0;
    std::optional<uint64_t> color;
};

struct Object {
    uint32_t id = 0;
    std::map<std::string, Property> props;

    void read(int fd, uint32_t object, uint32_t type)
    {
        id = object;
        std::unique_ptr<drmModeObjectProperties, decltype(&drmModeFreeObjectProperties)> list(
            drmModeObjectGetProperties(fd, id, type), drmModeFreeObjectProperties);
        check(bool(list), "Read DRM properties");
        for (uint32_t i = 0; i < list->count_props; ++i) {
            std::unique_ptr<drmModePropertyRes, decltype(&drmModeFreeProperty)> p(
                drmModeGetProperty(fd, list->props[i]), drmModeFreeProperty);
            check(bool(p), "Read DRM property");
            const std::string name(p->name);
            auto& prop = props[name];
            prop.id = p->prop_id;
            prop.saved = list->prop_values[i];
            if (name != "COLOR_SPACE" && name != "COLOR_ENCODING" && name != "COLOR_RANGE") continue;
            if (p->flags & DRM_MODE_PROP_IMMUTABLE) continue;
            for (int j = 0; j < p->count_enums; ++j) {
                const std::string label(p->enums[j].name);
                if ((name == "COLOR_SPACE" && (label == "JPEG" || label == "V4L2_COLORSPACE_JPEG")) ||
                    (name == "COLOR_ENCODING" && label.find("601") != std::string::npos) ||
                    (name == "COLOR_RANGE" && (label == "Full" || label == "YCbCr full range")))
                    prop.color = p->enums[j].value;
            }
            // Rockchip 5.10 的 COLOR_SPACE 是 V4L2 数值范围属性。
            if (name == "COLOR_SPACE" && (p->flags & DRM_MODE_PROP_RANGE) && p->count_values == 2 &&
                p->values[0] <= V4L2_COLORSPACE_JPEG && p->values[1] >= V4L2_COLORSPACE_JPEG)
                prop.color = V4L2_COLORSPACE_JPEG;
        }
    }

    const Property& get(const char* name) const
    {
        const auto it = props.find(name);
        if (it == props.end()) throw std::runtime_error(std::string("Missing DRM property: ") + name);
        return it->second;
    }

    void add(const Request& req, const char* name, uint64_t value) const
    {
        check(drmModeAtomicAddProperty(req.get(), id, get(name).id, value) >= 0, name);
    }

    void color(const Request& req, bool nv12) const
    {
        for (const auto& entry : props)
            if (entry.second.color)
                add(req, entry.first.c_str(), nv12 ? *entry.second.color : entry.second.saved);
    }
};

struct Plane : Object {
    void configure(const Request& req, uint32_t crtc, const DisplayBuffer& fb,
                   uint32_t x = 0, uint32_t y = 0, uint32_t w = 0, uint32_t h = 0) const
    {
        add(req, "FB_ID", fb ? fb->id : 0);
        add(req, "CRTC_ID", fb ? crtc : 0);
        if (!fb) return;
        add(req, "SRC_X", 0);
        add(req, "SRC_Y", 0);
        // DRM 源矩形使用 16.16 定点数，目标矩形使用整数像素。
        add(req, "SRC_W", uint64_t(fb->width) << 16);
        add(req, "SRC_H", uint64_t(fb->height) << 16);
        add(req, "CRTC_X", x);
        add(req, "CRTC_Y", y);
        add(req, "CRTC_W", w ? w : fb->width);
        add(req, "CRTC_H", h ? h : fb->height);
    }

    void restore(const Request& req) const
    {
        for (auto name : {"FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W", "SRC_H",
                          "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H"})
            add(req, name, get(name).saved);
    }
};

// 模式 blob 在同步提交完成后释放用户引用。
struct ModeBlob {
    int fd;
    uint32_t id = 0;
    ModeBlob(int fd, const drmModeModeInfo* mode) : fd(fd)
    {
        if (mode) check(drmModeCreatePropertyBlob(fd, mode, sizeof(*mode), &id) == 0, "Create MODE_ID");
    }
    ~ModeBlob() { if (id) drmModeDestroyPropertyBlob(fd, id); }
};
}

FrameBuffer::FrameBuffer(int card) : drm(card) {}
FrameBuffer::~FrameBuffer()
{
    if (pixels)
        munmap(pixels, size);
    if (id && drmModeRmFB(drm, id) != 0)
        std::perror("Remove DRM framebuffer");
    if (handle) {
        drm_mode_destroy_dumb object{};
        object.handle = handle;
        drmIoctl(drm, DRM_IOCTL_MODE_DESTROY_DUMB, &object);
    }
}

void FrameBuffer::allocateLinear(uint32_t width, uint32_t height, uint32_t format)
{
    this->width = width;
    this->height = height;
    this->format = format;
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

uint8_t* FrameBuffer::mapPixels() const
{
    drm_mode_map_dumb map{};
    map.handle = handle;
    check(drmIoctl(drm, DRM_IOCTL_MODE_MAP_DUMB, &map) == 0, "MAP_DUMB");
    auto* mapped = mmap(nullptr, size, PROT_WRITE, MAP_SHARED, drm, map.offset);
    check(mapped != MAP_FAILED, "Map DRM buffer");
    return static_cast<uint8_t*>(mapped);
}

void FrameBuffer::clear()
{
    // 待机背景只清零一次。
    auto* mapped = mapPixels();
    std::memset(mapped, 0, size);
    munmap(mapped, size);
}

struct DsiOutput::State {
    File card;
    Object connector, crtc;
    Plane video, primary;
    drmModeCrtc previous{};
    drmModeModeInfo mode{};
    unsigned crtcIndex = 0;
    bool active = false, pending = false;
    uint32_t sequence = 0;
    DisplayBuffer scanning, overlay, nextVideo, nextOsd;

    explicit State(const std::string& device) : card(open(device.c_str(), O_RDWR | O_CLOEXEC))
    {
        uint32_t crtc_ = 0, connector_ = 0;
        check(drmSetMaster(card.value) == 0, "DRM master");
        check(drmSetClientCap(card.value, DRM_CLIENT_CAP_ATOMIC, 1) == 0, "Atomic DRM capability");
        std::unique_ptr<drmModeRes, decltype(&drmModeFreeResources)> resources(
            drmModeGetResources(card.value), drmModeFreeResources);
        check(resources != nullptr, "DRM resources");
        // 从已连接的 DSI 找到原生模式，再经 encoder 定位 CRTC。
        for (int i = 0; i < resources->count_connectors; ++i) {
            std::unique_ptr<drmModeConnector, decltype(&drmModeFreeConnector)> candidate(
                drmModeGetConnector(card.value, resources->connectors[i]), drmModeFreeConnector);
            if (!candidate || candidate->connector_type != DRM_MODE_CONNECTOR_DSI ||
                candidate->connection != DRM_MODE_CONNECTED || !candidate->count_encoders || !candidate->count_modes)
                continue;
            const auto* selected = std::find_if(candidate->modes, candidate->modes + candidate->count_modes,
                [](const drmModeModeInfo& mode) {
                    return mode.type & DRM_MODE_TYPE_PREFERRED;
                });
            if (selected == candidate->modes + candidate->count_modes)
                selected = candidate->modes;
            const auto encoderId = candidate->encoder_id ? candidate->encoder_id : candidate->encoders[0];
            std::unique_ptr<drmModeEncoder, decltype(&drmModeFreeEncoder)> encoder(
                drmModeGetEncoder(card.value, encoderId), drmModeFreeEncoder);
            if (!encoder || !encoder->possible_crtcs)
                continue;
            connector_ = candidate->connector_id;
            mode = *selected;
            // possible_crtcs 的位号对应资源数组下标。
            crtc_ = encoder->crtc_id ? encoder->crtc_id : resources->crtcs[__builtin_ctz(encoder->possible_crtcs)];
            const auto* found = std::find(resources->crtcs, resources->crtcs + resources->count_crtcs, crtc_);
            crtcIndex = static_cast<unsigned>(found - resources->crtcs);
            break;
        }
        if (!crtc_ || crtcIndex >= static_cast<unsigned>(resources->count_crtcs))
            throw std::runtime_error("No DSI CRTC supports the connected panel");
        std::unique_ptr<drmModeCrtc, decltype(&drmModeFreeCrtc)> saved(
            drmModeGetCrtc(card.value, crtc_), drmModeFreeCrtc);
        check(saved != nullptr, "Get current CRTC");
        previous = *saved;
        connector.read(card.value, connector_, DRM_MODE_OBJECT_CONNECTOR);
        crtc.read(card.value, crtc_, DRM_MODE_OBJECT_CRTC);
        selectPlanes();
        std::printf("DSI master fd=%d connector=%u crtc=%u mode=%ux%u video=%u primary=%u\n",
                    card.value, connector.id, crtc.id, mode.hdisplay, mode.vdisplay, video.id, primary.id);
    }

    // 为 NV12 视频选择空闲叠加平面，为 ARGB 图层选择主平面。
    void selectPlanes()
    {
        std::unique_ptr<drmModePlaneRes, decltype(&drmModeFreePlaneResources)> planes(
            drmModeGetPlaneResources(card.value), drmModeFreePlaneResources);
        check(planes != nullptr, "DRM planes");
        for (uint32_t index = 0; index < planes->count_planes; ++index) {
            std::unique_ptr<drmModePlane, decltype(&drmModeFreePlane)> plane(
                drmModeGetPlane(card.value, planes->planes[index]), drmModeFreePlane);
            if (!plane || !(plane->possible_crtcs & (1U << crtcIndex)) ||
                (plane->crtc_id && plane->crtc_id != crtc.id))
                continue;
            Plane candidate;
            candidate.read(card.value, plane->plane_id, DRM_MODE_OBJECT_PLANE);
            const auto type = candidate.get("type").saved;
            const auto supports = [&](uint32_t fourcc) {
                const auto end = plane->formats + plane->count_formats;
                return std::find(plane->formats, end, fourcc) != end;
            };
            if (!video.id && type == DRM_PLANE_TYPE_OVERLAY && !plane->crtc_id &&
                supports(DRM_FORMAT_NV12))
                video = std::move(candidate);
            else if (type == DRM_PLANE_TYPE_PRIMARY && supports(DRM_FORMAT_ARGB8888))
                primary = std::move(candidate);
        }
        if (!video.id || !primary.id)
            throw std::runtime_error("DSI requires NV12 overlay and ARGB primary");
    }

    void modeset(const Request& req, const ModeBlob& blob, bool restore) const
    {
        connector.add(req, "CRTC_ID", restore ? connector.get("CRTC_ID").saved : crtc.id);
        crtc.add(req, "ACTIVE", restore ? crtc.get("ACTIVE").saved : 1);
        crtc.add(req, "MODE_ID", blob.id);
    }
};

DsiOutput::DsiOutput(const std::string& device) : state_(std::make_unique<State>(device)) {}

DsiOutput::~DsiOutput()
{
    try { restore(); } catch (const std::exception& e) { std::fprintf(stderr, "%s\n", e.what()); }
}

int DsiOutput::fd() const { return state_->card.value; }
uint32_t DsiOutput::width() const { return state_->mode.hdisplay; }
uint32_t DsiOutput::height() const { return state_->mode.vdisplay; }
uint32_t DsiOutput::flipSequence() const { return state_->sequence; }

void DsiOutput::present(const DisplayBuffer& video, const DisplayBuffer& osd)
{
    auto& s = *state_;
    if (s.pending) waitFlip();
    auto req = request();
    ModeBlob blob(fd(), s.active ? nullptr : &s.mode);
    const uint32_t flags = s.active ? 0 : DRM_MODE_ATOMIC_ALLOW_MODESET;
    if (!s.active) s.modeset(req, blob, false);
    if (s.video.props.count("rotation"))
        s.video.add(req, "rotation", DRM_MODE_ROTATE_0);
    const auto srcW = video->width;
    const auto srcH = video->height;
    // 保持视频宽高比并居中，剩余区域由输出背景填充。
    const auto w = std::min(width(), height() * srcW / srcH);
    const auto h = std::min(height(), width() * srcH / srcW);
    s.video.configure(req, s.crtc.id, video, (width() - w) / 2, (height() - h) / 2, w, h);
    s.video.color(req, video->format == DRM_FORMAT_NV12);
    uint32_t x = 0, y = 0;
    if (osd && osd->width != width()) {
        if (osd->width + 24 > width() || osd->height + 24 > height())
            throw std::invalid_argument("OSD exceeds panel");
        x = osd->width > osd->height ? 24 : width() - osd->width - 24;
        y = 24;
    }
    s.primary.configure(req, s.crtc.id, osd, x, y);
    if (osd) s.primary.add(req, "zpos", s.video.get("zpos").saved + 1);
    check(drmModeAtomicCommit(fd(), req.get(), flags | DRM_MODE_ATOMIC_TEST_ONLY, nullptr) == 0,
          "Test DSI planes");
    check(drmModeAtomicCommit(fd(), req.get(), flags, nullptr) == 0, "Present DSI planes");
    s.active = true;
    s.scanning = video;
    s.overlay = osd;
    std::printf("DSI present modeset=%d fb=%u osd=%u\n", !!flags, video->id, osd ? osd->id : 0);
}

void DsiOutput::submit(const DisplayBuffer& video, const DisplayBuffer& osd)
{
    auto& s = *state_;
    if (!s.active || s.pending) throw std::logic_error("Invalid flip state");
    auto req = request();
    s.video.add(req, "FB_ID", video->id);
    if (osd) s.primary.add(req, "FB_ID", osd->id);
    check(drmModeAtomicCommit(fd(), req.get(), DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK,
                              &s) == 0, "Submit DSI flip");
    s.pending = true;
    // 提交后的缓冲需持有到翻页完成，避免内核扫描时被释放。
    s.nextVideo = video;
    s.nextOsd = osd;
}

void DsiOutput::waitFlip()
{
    auto& s = *state_;
    drmEventContext event{};
    event.version = 2;
    event.page_flip_handler = [](int, unsigned sequence, unsigned, unsigned, void* data) {
        auto& state = *static_cast<State*>(data);
        state.sequence = sequence;
        state.pending = false;
    };
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    while (s.pending) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now()).count();
        if (remaining <= 0)
            throw std::runtime_error("Timed out waiting for display flip");
        pollfd pending{fd(), POLLIN, 0};
        const int ready = poll(&pending, 1, static_cast<int>(remaining));
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready == 0)
            throw std::runtime_error("Timed out waiting for display flip");
        check(ready == 1 && (pending.revents & POLLIN), "Wait for display event");
        check(drmHandleEvent(fd(), &event) == 0, "Read display event");
    }
    // 完成事件到达后更新扫描引用，此时旧视频缓冲才可复用。
    s.scanning = std::move(s.nextVideo);
    if (s.nextOsd) s.overlay = std::move(s.nextOsd);
}

void DsiOutput::restore()
{
    auto& s = *state_;
    if (!s.active) return;
    if (s.pending) waitFlip();
    ModeBlob blob(fd(), s.previous.mode_valid ? &s.previous.mode : nullptr);
    auto req = request();
    s.modeset(req, blob, true);
    s.video.restore(req);
    if (s.video.props.count("rotation")) s.video.add(req, "rotation", s.video.get("rotation").saved);
    s.video.color(req, false);
    s.primary.restore(req);
    s.primary.add(req, "zpos", s.primary.get("zpos").saved);
    check(drmModeAtomicCommit(fd(), req.get(), DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr) == 0,
          "Restore DSI state");
    s.active = false;
    s.scanning.reset();
    s.overlay.reset();
    std::puts("DSI restored");
}
