// 离屏边框对照，不申请 DRM master，不接入相机和扫描图层。
#include "preview_osd.hpp"
#include <cstddef>
#include <cstdint>
#include <cerrno>
#include <cairo/cairo.h>
#include <rga/im2d.hpp>
#include <rga/rga.h>
#include <xf86drm.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace {
constexpr int width = 1080, height = 1920, line = 4;
constexpr uint32_t color = 0xff20ffb0;
// RGA 填充值按 ABGR 传入，BGRA 缓冲按小端 ARGB 读回。
constexpr uint32_t rgaColor = (color & 0xff00ff00u) | ((color & 0xff) << 16) | ((color >> 16) & 0xff);
using Clock = std::chrono::steady_clock;

void check(int rc, const char* name)
{
    if (rc < 0)
        throw std::system_error(errno, std::generic_category(), name);
}

struct Target {
    int drm = -1, fd = -1;
    drm_mode_create_dumb buf{};
    uint8_t* data = nullptr;
    rga_buffer_handle_t handle = 0;
    rga_buffer_t dst{};

    void openBuffer(const char* node)
    {
        drm = open(node, O_RDWR | O_CLOEXEC);
        check(drm, node);
        buf.width = width;
        buf.height = height;
        buf.bpp = 32;
        check(drmIoctl(drm, DRM_IOCTL_MODE_CREATE_DUMB, &buf), "CREATE_DUMB");
        if (buf.pitch < width * 4 || buf.pitch % 4 || buf.size < buf.pitch * height)
            throw std::runtime_error("Invalid pitch");
        check(drmPrimeHandleToFD(drm, buf.handle, DRM_CLOEXEC | DRM_RDWR, &fd), "PRIME");
        auto* ptr = mmap(nullptr, buf.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (ptr == MAP_FAILED)
            throw std::system_error(errno, std::generic_category(), "mmap");
        data = static_cast<uint8_t*>(ptr);
        handle = importbuffer_fd(fd, int(buf.size));
        if (!handle)
            throw std::runtime_error("RGA import");
        dst = wrapbuffer_handle(handle, width, height, RK_FORMAT_BGRA_8888, int(buf.pitch / 4), height);
    }

    void sync(uint64_t flags)
    {
        dma_buf_sync access{flags};
        check(ioctl(fd, DMA_BUF_IOCTL_SYNC, &access), "DMA_BUF_IOCTL_SYNC");
    }

    ~Target()
    {
        if (handle) releasebuffer_handle(handle);
        if (data) munmap(data, buf.size);
        if (fd >= 0) close(fd);
        if (drm >= 0) close(drm);
    }
};

void drawRga(Target& target, std::vector<im_rect>& boxes, bool batch)
{
    if (boxes.empty()) return;
    if (!batch) {
        auto rc = imrectangleArray(target.dst, boxes.data(), boxes.size(), rgaColor, line);
        if (rc != IM_STATUS_SUCCESS) throw std::runtime_error(imStrError(rc));
        return;
    }
    // RK3568 当前 SDK 每批上限 50 个任务，每框四条边。
    constexpr size_t limit = 50 / 4;
    for (size_t i = 0; i < boxes.size(); i += limit) {
        auto job = imbeginJob();
        if (!job) throw std::runtime_error("imbeginJob");
        auto rc = imrectangleTaskArray(job, target.dst, boxes.data() + i,
                                       std::min(limit, boxes.size() - i), rgaColor, line);
        if (rc != IM_STATUS_SUCCESS) {
            imcancelJob(job);
            throw std::runtime_error(imStrError(rc));
        }
        rc = imendJob(job, IM_SYNC);
        if (rc != IM_STATUS_SUCCESS) throw std::runtime_error(imStrError(rc));
    }
}

// 与预览一致，先在普通内存绘制，再按边复制到 DRM。
void drawCpu(Target& target, cairo_t* cr, const std::vector<im_rect>& boxes)
{
    if (boxes.empty()) return;
    for (auto b : boxes) {
        cairo_rectangle(cr, b.x + line / 2, b.y + line / 2, b.width - line, b.height - line);
        cairo_stroke(cr);
    }
    auto* surface = cairo_get_target(cr);
    cairo_surface_flush(surface);
    if (cairo_status(cr) || cairo_surface_status(surface))
        throw std::runtime_error("Cairo stroke");
    const auto* src = cairo_image_surface_get_data(surface);
    const auto stride = cairo_image_surface_get_stride(surface);
    const auto copy = [&](int x, int y, int w, int h) {
        for (int row = y; row < y + h; ++row)
            std::memcpy(target.data + row * target.buf.pitch + x * 4,
                        src + row * stride + x * 4, w * 4);
    };
    target.sync(DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
    for (auto b : boxes) {
        copy(b.x, b.y, b.width, line);
        copy(b.x, b.y + b.height - line, b.width, line);
        copy(b.x, b.y + line, line, b.height - 2 * line);
        copy(b.x + b.width - line, b.y + line, line, b.height - 2 * line);
    }
    target.sync(DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
}

template<class Draw>
void timeDraw(const char* name, int count, Draw draw)
{
    for (int i = 0; i < 5; ++i) draw();
    std::array<double, 100> times{};
    for (double& t : times) {
        auto start = Clock::now();
        draw();
        t = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    }
    std::sort(times.begin(), times.end());
    std::printf("rect method=%s boxes=%d n=100 mean_ms=%.4f p95_ms=%.4f max_ms=%.4f\n",
                name, count, std::accumulate(times.begin(), times.end(), 0.0) / times.size(),
                times[94], times.back());
}

// 附加参考，调用课设实际 OSD，移动框以触发重绘。
void measureOverlay(Target& target, const std::vector<im_rect>& boxes)
{
    PreviewOsd osd("RGA", true, true, true);
    Detections results;
    for (auto b : boxes)
        results.boxes.push_back({b.x, b.y, b.x + b.width, b.y + b.height, 0.92f, "person",
                                 unsigned(results.boxes.size() + 1)});
    target.sync(DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
    osd.prepare(target.data, target.buf.pitch);
    target.sync(DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
    timeDraw("full_osd", boxes.size(), [&] {
        unsigned frame = ++results.generation;
        for (size_t i = 0; i < boxes.size(); ++i) {
            int x = boxes[i].x + int(frame % 2) * 8;
            results.boxes[i].left = x;
            results.boxes[i].right = x + boxes[i].width;
        }
        target.sync(DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
        bool updated = osd.update(target.data, target.buf.pitch, frame, frame, 0, results);
        target.sync(DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
        if (!updated) throw std::runtime_error("OSD update skipped");
    });
}

template<class Draw>
void measure(Target& target, const char* name, int count, const std::vector<uint32_t>& expected, Draw draw)
{
    target.sync(DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
    std::memset(target.data, 0, target.buf.size);
    target.sync(DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
    draw();
    // 单次绘制后校验可见区，包括背景透明度和通道顺序。
    target.sync(DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    unsigned errors = 0;
    for (int y = 0; y < height; ++y) {
        auto* row = reinterpret_cast<uint32_t*>(target.data + y * target.buf.pitch);
        for (int x = 0; x < width; ++x)
            if (row[x] != expected[y * width + x] && errors++ == 0)
                std::fprintf(stderr, "%s (%d,%d) got=%08x expected=%08x\n",
                             name, x, y, row[x], expected[y * width + x]);
    }
    target.sync(DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    if (errors) throw std::runtime_error("Pixel mismatch");
    timeDraw(name, count, draw);
}
}

int main(int argc, char** argv)
try {
    Target target;
    target.openBuffer(argc > 1 ? argv[1] : "/dev/dri/renderD128");
    std::printf("ARGB8888 %dx%d pitch=%u line=%d\n", width, height, target.buf.pitch, line);
    auto* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    std::unique_ptr<cairo_t, decltype(&cairo_destroy)> cr(cairo_create(surface), cairo_destroy);
    cairo_surface_destroy(surface);
    cairo_set_line_width(cr.get(), line);
    cairo_set_source_rgb(cr.get(), 32./255, 1, 176./255);
    for (int count : {0, 1, 5, 10, 20}) {
        std::vector<im_rect> boxes;
        std::vector<uint32_t> expected(width * height);
        for (int i = 0; i < count; ++i) {
            im_rect b{16 + i % 4 * 264, 32 + i / 4 * 368, 232, 320};
            boxes.push_back(b);
            for (int y = 0; y < b.height; ++y)
                for (int x = 0; x < b.width; ++x)
                    if (x < line || y < line || x >= b.width - line || y >= b.height - line)
                        expected[(b.y + y) * width + b.x + x] = color;
        }
        measure(target, "cairo", count, expected, [&] { drawCpu(target, cr.get(), boxes); });
        measure(target, "array", count, expected, [&] { drawRga(target, boxes, false); });
        measure(target, "job", count, expected, [&] { drawRga(target, boxes, true); });
        if (count) measureOverlay(target, boxes);
    }
    std::puts("Border pixel checks passed");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "OSD benchmark: %s\n", e.what());
    return 1;
}
