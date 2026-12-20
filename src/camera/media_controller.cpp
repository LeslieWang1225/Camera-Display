#include "media_controller.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <glob.h>
#include <linux/media.h>
#include <linux/media-bus-format.h>
#include <map>
#include <set>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace {
constexpr unsigned sensorPad = 0, ispSink = 0, ispSource = 2;

struct Node {
    explicit Node(const std::string& path) : name(path), fd(open(path.c_str(), O_RDWR | O_CLOEXEC))
    {
        if (fd < 0) throw std::system_error(errno, std::generic_category(), path);
    }
    ~Node() { if (fd >= 0) close(fd); }
    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;

    void call(unsigned long request, void* data, const char* op) const
    {
        int rc;
        do { rc = ioctl(fd, request, data); } while (rc < 0 && errno == EINTR);
        if (rc < 0) throw std::system_error(errno, std::generic_category(), name + " " + op);
    }

    std::string name;
    int fd;
};

dev_t deviceId(const std::string& path)
{
    struct stat info{};
    if (stat(path.c_str(), &info) < 0)
        throw std::system_error(errno, std::generic_category(), path);
    if (!S_ISCHR(info.st_mode)) throw std::runtime_error("Not a device: " + path);
    return info.st_rdev;
}

// 用设备号解析路径，并验证 sysfs 返回的节点确实对应此实体。
std::string devicePath(const media_entity_desc& entity)
{
    const auto& id = entity.dev;
    std::ifstream file("/sys/dev/char/" + std::to_string(id.major) + ":" +
                       std::to_string(id.minor) + "/uevent");
    std::string line;
    while (std::getline(file, line)) {
        if (line.compare(0, 8, "DEVNAME=") != 0) continue;
        const auto path = "/dev/" + line.substr(8);
        if (deviceId(path) == makedev(id.major, id.minor)) return path;
    }
    throw std::runtime_error(std::string("Cannot resolve entity: ") + entity.name);
}

// 仅接受连接完整且能够追溯到 IMX415 的 RKISP 拓扑。
CameraNodes enumerate(const Node& media)
{
    media_device_info info{};
    media.call(MEDIA_IOC_DEVICE_INFO, &info, "DEVICE_INFO");
    CameraNodes nodes;
    nodes.driver = info.driver;
    if (nodes.driver.find("rkisp") == std::string::npos) return {};

    std::map<unsigned, media_entity_desc> entities;
    unsigned isp = 0, mainId = 0, selfId = 0;
    media_entity_desc entity{};
    for (;;) {
        entity.id |= MEDIA_ENT_ID_FLAG_NEXT;
        try {
            media.call(MEDIA_IOC_ENUM_ENTITIES, &entity, "ENUM_ENTITIES");
        } catch (const std::system_error& e) {
            if (e.code().value() == EINVAL) break;
            throw;
        }
        entities.emplace(entity.id, entity);
        const std::string name = entity.name;
        if (name == "rkisp-isp-subdev") isp = entity.id;
        if (name == "rkisp_mainpath") mainId = entity.id;
        if (name == "rkisp_selfpath") selfId = entity.id;
    }
    if (!isp || !mainId || !selfId) return {};

    // 内核只枚举出边，反向索引用于查找 ISP 实际连接的传感器。
    std::multimap<unsigned, unsigned> upstream;
    for (const auto& [id, item] : entities) {
        if (!item.links) continue;
        std::vector<media_link_desc> links(item.links);
        media_links_enum query{};
        query.entity = id;
        query.links = links.data();
        media.call(MEDIA_IOC_ENUM_LINKS, &query, "ENUM_LINKS");
        for (const auto& link : links)
            if (link.flags & MEDIA_LNK_FL_ENABLED)
                upstream.emplace(link.sink.entity, id);
    }
    const auto connected = [&](unsigned id) {
        const auto range = upstream.equal_range(id);
        for (auto it = range.first; it != range.second; ++it)
            if (it->second == isp) return true;
        return false;
    };
    if (!connected(mainId) || !connected(selfId)) return {};
    nodes.isp = devicePath(entities.at(isp));
    nodes.mainPath = devicePath(entities.at(mainId));
    nodes.selfPath = devicePath(entities.at(selfId));
    std::vector<unsigned> pending{isp};
    std::set<unsigned> visited;
    while (!pending.empty()) {
        const auto id = pending.back();
        pending.pop_back();
        if (!visited.insert(id).second) continue;
        const auto& item = entities.at(id);
        if (std::strstr(item.name, "imx415")) {
            if (!nodes.sensor.empty()) throw std::runtime_error("Multiple active IMX415 sensors");
            nodes.sensorName = item.name;
            nodes.sensor = devicePath(item);
            continue;
        }
        const auto range = upstream.equal_range(id);
        for (auto it = range.first; it != range.second; ++it)
            pending.push_back(it->second);
    }
    return nodes;
}

bool sameFormat(const v4l2_subdev_format& a, const v4l2_subdev_format& b)
{
    return a.format.code == b.format.code && a.format.width == b.format.width &&
           a.format.height == b.format.height;
}

bool sameRect(const v4l2_rect& a, const v4l2_rect& b)
{
    return a.left == b.left && a.top == b.top && a.width == b.width && a.height == b.height;
}
}

MediaController::MediaController(const std::string& device)
{
    const dev_t requested = device.empty() ? 0 : deviceId(device);
    glob_t paths{};
    const int result = glob("/dev/media[0-9]*", 0, nullptr, &paths);
    struct Cleanup {
        glob_t& paths;
        ~Cleanup() { globfree(&paths); }
    } cleanup{paths};
    if (result != 0) throw std::runtime_error("No media devices found");
    for (size_t i = 0; i < paths.gl_pathc; ++i) {
        Node media(paths.gl_pathv[i]);
        nodes_ = enumerate(media);
        if (nodes_.sensor.empty()) continue;
        if (requested && requested != deviceId(nodes_.mainPath) && requested != deviceId(nodes_.selfPath))
            continue;
        // 持有媒体设备锁直到恢复结束，防止同类会话并发修改。
        if (flock(media.fd, LOCK_EX | LOCK_NB) < 0)
            throw std::system_error(errno, std::generic_category(), "Lock " + media.name);
        original_ = read();
        fps_ = original_.fps();
        outputCrop_ = original_.outputCrop.r;
        mediaFd_ = media.fd;
        media.fd = -1;
        std::printf("camera media=%s sensor=%s isp=%s main=%s self=%s fps=%u\n",
                    media.name.c_str(), nodes_.sensor.c_str(), nodes_.isp.c_str(),
                    nodes_.mainPath.c_str(), nodes_.selfPath.c_str(), fps_);
        return;
    }
    throw std::runtime_error("No active IMX415/RKISP pipeline for " +
                             (device.empty() ? std::string("MainPath") : device));
}

MediaController::~MediaController()
{
    if (mediaFd_ < 0) return;
    try { restore(); }
    catch (const std::exception& e) { std::fprintf(stderr, "Camera restore: %s\n", e.what()); }
    if (mediaFd_ >= 0) close(mediaFd_);
}

unsigned MediaController::State::fps() const
{
    const auto& f = sensor.format;
    const auto& t = interval.interval;
    const bool full = f.code == MEDIA_BUS_FMT_SGBRG10_1X10 && f.width == 3864 && f.height == 2192;
    const bool bin = f.code == MEDIA_BUS_FMT_SGBRG12_1X12 && f.width == 1944 && f.height == 1097;
    if (t.numerator && (full || bin) && t.denominator == 30ULL * t.numerator) return 30;
    if (t.numerator && bin && t.denominator == 60ULL * t.numerator) return 60;
    throw std::runtime_error("Unsupported IMX415 format or frame interval");
}

bool MediaController::State::matches(const State& other) const
{
    const auto& a = interval.interval;
    const auto& b = other.interval.interval;
    return sameFormat(sensor, other.sensor) && a.numerator && b.numerator &&
           uint64_t(a.numerator) * b.denominator == uint64_t(b.numerator) * a.denominator &&
           sameFormat(sink, other.sink) && sameFormat(source, other.source) &&
           sameRect(inputCrop.r, other.inputCrop.r) && sameRect(outputCrop.r, other.outputCrop.r) &&
           sameRect(mainCrop.r, other.mainCrop.r) && sameRect(selfCrop.r, other.selfCrop.r);
}

MediaController::State MediaController::read() const
{
    Node sensor(nodes_.sensor), isp(nodes_.isp);
    State state;
    auto format = [](const Node& node, unsigned pad, v4l2_subdev_format& fmt) {
        fmt.which = V4L2_SUBDEV_FORMAT_ACTIVE;
        fmt.pad = pad;
        node.call(VIDIOC_SUBDEV_G_FMT, &fmt, "G_FMT");
    };
    auto crop = [&](unsigned pad, v4l2_subdev_selection& sel) {
        sel.which = V4L2_SUBDEV_FORMAT_ACTIVE;
        sel.pad = pad;
        sel.target = V4L2_SEL_TGT_CROP;
        isp.call(VIDIOC_SUBDEV_G_SELECTION, &sel, "G_SELECTION");
    };
    auto video = [](const std::string& path, v4l2_selection& sel) {
        sel.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        sel.target = V4L2_SEL_TGT_CROP;
        Node(path).call(VIDIOC_G_SELECTION, &sel, "G_SELECTION");
    };
    format(sensor, sensorPad, state.sensor);
    state.interval.pad = sensorPad;
    sensor.call(VIDIOC_SUBDEV_G_FRAME_INTERVAL, &state.interval, "G_FRAME_INTERVAL");
    format(isp, ispSink, state.sink);
    format(isp, ispSource, state.source);
    crop(ispSink, state.inputCrop);
    crop(ispSource, state.outputCrop);
    video(nodes_.mainPath, state.mainCrop);
    video(nodes_.selfPath, state.selfCrop);
    return state;
}

// 按链路顺序写入配置，再回读检查驱动是否调整了请求值。
void MediaController::apply(State state)
{
    const auto expected = state;
    Node sensor(nodes_.sensor), isp(nodes_.isp);
    sensor.call(VIDIOC_SUBDEV_S_FMT, &state.sensor, "S_FMT");
    sensor.call(VIDIOC_SUBDEV_S_FRAME_INTERVAL, &state.interval, "S_FRAME_INTERVAL");
    isp.call(VIDIOC_SUBDEV_S_FMT, &state.sink, "S_FMT sink");
    isp.call(VIDIOC_SUBDEV_S_SELECTION, &state.inputCrop, "S_SELECTION sink");
    isp.call(VIDIOC_SUBDEV_S_SELECTION, &state.outputCrop, "S_SELECTION source");
    isp.call(VIDIOC_SUBDEV_S_FMT, &state.source, "S_FMT source");
    Node(nodes_.mainPath).call(VIDIOC_S_SELECTION, &state.mainCrop, "S_SELECTION");
    Node(nodes_.selfPath).call(VIDIOC_S_SELECTION, &state.selfCrop, "S_SELECTION");
    if (!read().matches(expected)) throw std::runtime_error("Camera configuration readback mismatch");
    fps_ = expected.fps();
    outputCrop_ = expected.outputCrop.r;
}

bool MediaController::usesMainPath(const std::string& path) const
{
    return deviceId(path) == deviceId(nodes_.mainPath);
}

// 在 1080p 的 30/60 帧模式间切换，写入失败时尝试恢复上一状态。
void MediaController::toggle()
{
    const auto previous = read();
    auto next = previous;
    next.interval.interval = {1, previous.fps() == 60 ? 30u : 60u};
    next.sensor.format.code = MEDIA_BUS_FMT_SGBRG12_1X12;
    next.sensor.format.width = 1944;
    next.sensor.format.height = 1097;
    next.sink.format = next.sensor.format;
    next.inputCrop.r = {12, 8, 1920, 1080};
    next.outputCrop.r = next.mainCrop.r = next.selfCrop.r = {0, 0, 1920, 1080};
    next.source.format.code = MEDIA_BUS_FMT_YUYV8_2X8;
    next.source.format.width = 1920;
    next.source.format.height = 1080;
    try {
        apply(next);
    } catch (...) {
        try { apply(previous); }
        catch (const std::exception& e) { std::fprintf(stderr, "Camera rollback: %s\n", e.what()); }
        throw;
    }
    // 保存切换前的配置，直到新会话确认 ISP 的 3A 模块就绪。
    previous_ = previous;
    std::printf("camera mode=1080p%u\n", fps_);
}

void MediaController::rollback()
{
    if (!previous_) return;
    apply(*previous_);
    previous_.reset();
    std::fprintf(stderr, "Camera restored previous mode (%u fps)\n", fps_);
}

void MediaController::restore()
{
    if (mediaFd_ < 0) return;
    if (!read().matches(original_)) apply(original_);
    close(mediaFd_);
    mediaFd_ = -1;
}
