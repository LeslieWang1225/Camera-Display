#include "display_preview.hpp"
#include "capture/capture_stats.hpp"
#include "drm_display.hpp"
#include "osd_worker.hpp"

#include <fstream>
#include <optional>
#include <rga/im2d.hpp>
#include <rga/rga.h>

namespace {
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
                const FrameBuffer& target, unsigned targetIndex)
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
                  "Display PRIME export");
            output.fd.reset(new File(fd));
            output.handle.reset(new RgaHandle(importbuffer_fd(
                fd, target.pitch, panelHeight, RK_FORMAT_YCbCr_420_SP)));
        }
        auto source = wrapbuffer_handle(input->value, format.width, format.height,
                                        RK_FORMAT_YCbCr_420_SP, format.stride, format.height);
        auto destination = wrapbuffer_handle(output.handle->value, panelWidth, panelHeight,
                                             RK_FORMAT_YCbCr_420_SP, target.pitch, panelHeight);
        const im_rect inputRect{0, 0, static_cast<int>(format.width), static_cast<int>(format.height)};
        const im_rect outputRect{0, 0, panelWidth, panelHeight};
        const auto result = improcess(source, destination, {}, inputRect, outputRect, {},
                                      IM_SYNC | IM_HAL_TRANSFORM_ROT_270);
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

bool ispReady()
{
    // 本板即使首包参数超时也会出帧，检查实际生效的白平衡和曝光统计。
    std::ifstream status("/proc/rkisp-vir0");
    std::string key, state, rest;
    unsigned found = 0, enabled = 0;
    while (status >> key >> state) {
        if (key == "AWBGAIN" || key == "RAWAWB" || key == "RAWAE0") {
            ++found;
            if (state.compare(0, 3, "ON(") == 0) ++enabled;
        }
        std::getline(status, rest);
    }
    if (found != 3) throw std::runtime_error("Cannot read ISP 3A status");
    return enabled == 3;
}

CameraFrame captureFrame(V4L2Capture& camera, const std::atomic<bool>& stopRequested, bool checkAiq)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    unsigned valid = 0, inactive = 0;
    while (!stopRequested && std::chrono::steady_clock::now() < deadline) {
        CameraFrame frame{};
        if (camera.dequeue(frame, 250) != DequeueResult::FrameReady)
            continue;
        // 预热仍需 25 帧，提前识别首包超时，避免无效等待。
        if (!(frame.flags & V4L2_BUF_FLAG_ERROR)) {
            ++valid;
            if (checkAiq && valid % 5 == 0) {
                inactive = ispReady() ? 0 : inactive + 1;
                if (inactive == 3) {
                    camera.requeue(frame.index);
                    throw AiqStartupError();
                }
            }
            if (valid >= 25 && !inactive) return frame;
        }
        camera.requeue(frame.index);
    }
    throw std::runtime_error("Timed out waiting for a valid camera frame");
}

CaptureConfig captureConfig(const PreviewConfig& preview)
{
    const bool direct = preview.path == PreviewPath::DmaBufDirect;
    if (preview.seconds < 1 || preview.seconds > 1800)
        throw std::invalid_argument("Preview duration must be 1..1800 s");
    CaptureConfig config;
    config.device = preview.device;
    // RGA 旋转全幅 1080p，另外两条路径使用 4K 裁切区域。
    if (preview.path == PreviewPath::Rga) {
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

// 待机时只保留显示资源，相机和推理均已关闭。
void displayStandby(const uint8_t* pixels, const std::atomic<bool>& stop)
{
    PreviewOsd layout("", false, true, true);
    DsiOutput display("/dev/dri/card0", layout);
    FrameBuffer background(display.fd()), panel(display.fd());
    ResetScanout reset(display);
    background.allocateLinear(panelWidth, panelHeight, DRM_FORMAT_NV12);
    background.clear();
    panel.allocateLinear(panelWidth, panelHeight, DRM_FORMAT_ARGB8888);
    panel.pixels = panel.mapPixels();
    for (unsigned y = 0; y < panelHeight; ++y)
        std::memcpy(panel.pixels + y * panel.pitch, pixels + y * panelWidth * 4, panelWidth * 4);
    display.presentOverlay(background.id, true, panel.id);
    while (!stop)
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
}

void displayStream(const PreviewConfig& config, const std::atomic<bool>& stopRequested)
{
    using Clock = std::chrono::steady_clock;
    const bool direct = config.path == PreviewPath::DmaBufDirect;
    const bool rga = config.path == PreviewPath::Rga;
    const bool nv12 = direct || rga;
    V4L2Capture camera(captureConfig(config));
    PipelineProfile queue, osdProfile, rgaProfile, commit, flipWait, endToEnd, service;
    const bool boxes = config.panel || (config.yolo && !(queue.enabled && std::getenv("COURSE_PROFILE_NO_BOXES")));
    PipelineProfile osdRedraw, osdReuse, redrawService, reuseService, resultToFlip;
    const bool asyncOsd = boxes && !(queue.enabled && std::getenv("COURSE_PROFILE_SYNC_OSD"));
    uint32_t previousFlip = 0, lastSkipped = 0, redrawDrops = 0, startupDrops = 0;
    uint32_t missedRedraw = 0, missedReuse = 0, invalidIntervals = 0;
    bool previousRedraw = false;
    PreviewOsd statusBar(direct ? "DMA-BUF" : (rga ? "RGA" : "CPU"), config.async, rga, boxes, config.panel != nullptr);
    DsiOutput display(config.drmDevice, statusBar);
    uint32_t displayed = 0, flips = 0, errors = 0, timeouts = 0;
    CaptureStats capture;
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
            if (config.panel)
                config.panel->paint(osdA.pixels, osdA.pitch, 0, 0, 0, config.panel->detect);
        }
        ResetScanout reset(display);
        std::unique_ptr<RgaProcessor> processor;
        std::vector<uint8_t> cpuCrop;
        std::optional<CpuScaleMap> cpuScale;
        if (!direct) {
            const auto fourcc = rga ? DRM_FORMAT_NV12 : DRM_FORMAT_XRGB8888;
            targetA.allocateLinear(panelWidth, panelHeight, fourcc);
            targetB.allocateLinear(panelWidth, panelHeight, fourcc);
            std::printf("target=%s pitch=%u bytes=%llu\n", rga ? "NV12" : "XR24",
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
        std::optional<YoloDetector> detector;
        // Qt 直启检测也等主路预热完成，再由绘制线程开启副路。
        if (config.yolo && !config.panel)
            detector.emplace().start();
        auto acquired = captureFrame(camera, stopRequested, config.panel != nullptr);
        // 预览统计从预热后的首帧开始。
        start = Clock::now();
        const auto deadline = config.panel ? Clock::time_point::max() : start + std::chrono::seconds(config.seconds);
        uint32_t scanning = 0;
        const auto& format = camera.format();
        const auto& region = rga ? camera.crop() : config.crop;
        std::printf("mode=preview path=%s device=%s drm=%s crop=%d,%d,%u,%u\n",
                    direct ? "dmabuf-direct" : (rga ? "rga" : "cpu"),
                    config.device.c_str(), config.drmDevice.c_str(),
                    region.left, region.top, region.width, region.height);
        std::printf("Source NV12 %ux%u stride=%u Y=%u UV=%u buffers=%zu\n",
                    format.width, format.height, format.stride, acquired.offsets[0], acquired.offsets[1],
                    camera.bufferCount());
        std::printf("async=%d osd=%d\n", config.async, config.osd);
        auto dequeued = Clock::now();
        Detections results;
        const Detections emptyResults;
        // 绘制时才读取最新推理结果，视频线程只传统计快照。
        uint64_t boxCount = 0;
        uint32_t redraws = 0;
        auto drawOsd = [&](int slot, OsdWorker::Stats stats) {
            const auto begin = Clock::now();
            const bool detecting = config.panel ? config.panel->detect.load() : config.yolo;
            bool changed = false;
            // 副路生命周期由绘制线程串行管理，视频线程不等待模型启停。
            if (detecting != detector.has_value()) {
                changed = true;
                results = {};
                if (detecting) {
                    detector.emplace().start();
                } else {
                    detector->finish();
                    detector.reset();
                }
                std::printf("ui detector=%s\n", detecting ? "on" : "off");
            }
            if (detector)
                detector->read(results);
            auto& layer = *layers[slot];
            const auto& input = boxes ? results : emptyResults;
            const bool updated = statusBar.update(layer.pixels, layer.pitch, stats.captured,
                                                  stats.displayed, stats.skipped, input, changed);
            if (updated && config.panel)
                config.panel->paint(layer.pixels, layer.pitch, stats.captured, stats.displayed,
                                    input.generation, detecting);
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
                    processor->render(format, frame, target, displayed % 2);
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
            const bool overlay = nv12 || config.osd;
            if (!displayed) {
                if (overlay)
                    display.presentOverlay(fb, nv12, osd);
                else
                    display.presentRgb(fb);
                display.waitVBlank();
            } else {
                const auto submitted = Clock::now();
                if (overlay)
                    display.flipOverlay(fb, osd, commit, flipWait, worker);
                else
                    display.flipRgb(fb);
                const auto waitMs = profileMs(submitted, Clock::now());
                flipTime += waitMs;
                if (!config.panel || queue.enabled)
                    flipSamples.push_back(waitMs);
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
            capture.observe(acquired, config.sensorFps);
            if (acquired.flags & V4L2_BUF_FLAG_ERROR) {
                ++errors;
                camera.requeue(acquired.index);
            } else {
                worker.submit(acquired, capture.count, dequeued);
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
        if (endToEnd.enabled || config.panel)
            std::printf("profile osd async=%d draws=%u boxes_mean=%.2f\n",
                        asyncOsd, redraws, redraws ? double(boxCount) / redraws : 0);
        if (endToEnd.enabled) {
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
        if (detector)
            detector->finish();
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
    std::sort(flipSamples.begin(), flipSamples.end());
    char percentile[48]{};
    if (!flipSamples.empty())
        std::snprintf(percentile, sizeof(percentile), " flip_p95_ms=%.3f", flipSamples[(flipSamples.size() - 1) * 95 / 100]);
    if (config.sensorFps)
        std::printf("capture sequence_pairs=%llu\n", static_cast<unsigned long long>(capture.pairs));
    std::printf("captured=%u displayed=%u flip_done=%u gaps=%llu errors=%u timeouts=%u "
                "skipped=%u osd_updates=%u capture_fps=%.2f display_fps=%.2f rga_mean_ms=%.3f "
                "cpu_mean_ms=%.3f flip_mean_ms=%.3f%s stopped=%s\n",
                capture.count, displayed, flips, static_cast<unsigned long long>(capture.gaps), errors, timeouts,
                skipped, osdUpdates, capture.fps(), elapsed > 0 ? displayed / elapsed : 0,
                rga && displayed ? processingTime / displayed : 0,
                !nv12 && displayed ? processingTime / displayed : 0,
                flips ? flipTime / flips : 0, percentile, stopRequested ? "signal" : "normal");
    std::puts("Display released; camera format restored");
    if (capture.count != displayed + skipped + errors)
        throw std::runtime_error("Preview frame accounting mismatch");
    if (errors || timeouts || capture.gaps || displayed == 0)
        throw std::runtime_error("Preview finished with capture errors, gaps or timeouts");
}
