#include "display_preview.hpp"
#include "capture/capture_stats.hpp"
#include "drm_display.hpp"
#include "frame_processor.hpp"
#include "osd_renderer.hpp"
#include "osd_worker.hpp"
#include "pipeline_profile.hpp"
#include "preview_worker.hpp"
#include "camera/aiq_manager.hpp"

#include <cstring>
#include <optional>
#include <poll.h>
#include <drm_fourcc.h>

namespace {
using Clock = std::chrono::steady_clock;
// 丢弃预热帧，仅把达到预热要求的有效帧交给预览流水线。
std::optional<CameraFrame> captureFrame(V4L2Capture& camera, const StopEvent& stopRequested, AiqManager& aiq)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    unsigned valid = 0;
    while (!stopRequested && std::chrono::steady_clock::now() < deadline) {
        CameraFrame frame{};
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0) break;
        if (camera.dequeue(frame, remaining.count(), stopRequested.fd()) != DequeueResult::FrameReady)
            continue;
        // 3A 提前就绪时也保留完整预热期，避免首帧曝光跳变。
        if (!(frame.flags & V4L2_BUF_FLAG_ERROR)) {
            aiq.observeFrame();
            if (++valid >= AiqManager::warmupFrames) return frame;
        }
        camera.requeue(frame.index);
    }
    if (stopRequested) return std::nullopt;
    throw std::runtime_error("Timed out waiting for a valid camera frame");
}

CaptureConfig captureConfig(const PreviewConfig& preview, uint32_t panelWidth, uint32_t panelHeight)
{
    if (preview.seconds < 1 || preview.seconds > 1800)
        throw std::invalid_argument("Preview duration must be 1..1800 s");
    CaptureConfig config;
    config.device = preview.device;
    // 所有路径先取横向全幅，旋转后与面板一一对应。
    config.width = panelHeight;
    config.height = panelWidth;
    const auto& crop = preview.crop;
    config.useCrop = crop.width != 0;
    if (config.useCrop) {
        // 裁切坐标和尺寸须满足 NV12 偶数对齐，并与面板宽高比兼容。
        if (crop.left < 0 || crop.top < 0 || !crop.height ||
            (crop.left | crop.top | crop.width | crop.height) % 2)
            throw std::invalid_argument("NV12 crop must be even and nonempty");
        // 兼容显式指定的旧竖向裁切。旋转后由 KMS 等比居中。
        if (uint64_t(crop.width) * panelHeight == uint64_t(crop.height) * panelWidth)
            std::swap(config.width, config.height);
        else if (uint64_t(crop.width) * panelWidth != uint64_t(crop.height) * panelHeight)
            throw std::invalid_argument("Crop must match the panel aspect before or after rotation");
    }
    if (preview.async) config.bufferCount = 6;
    config.crop = preview.crop;
    return config;
}

// 分别统计采集、显示、主动替换和各处理阶段的耗时。
struct PipelineStats {
    PipelineProfile queue, osdProfile, processingProfile, commit, flipWait, endToEnd, service;
    PipelineProfile osdRedraw, osdReuse, redrawService, reuseService, resultToFlip;
    uint32_t previousFlip = 0, lastSkipped = 0, redrawDrops = 0, startupDrops = 0;
    uint32_t missedRedraw = 0, missedReuse = 0, invalidIntervals = 0;
    bool previousRedraw = false;
    uint32_t displayed = 0, flips = 0, errors = 0, timeouts = 0;
    CaptureStats capture;
    uint32_t skipped = 0, osdUpdates = 0;
    double processingTime = 0, flipTime = 0;
    std::vector<double> flipSamples;
    uint64_t boxCount = 0;
    uint32_t redraws = 0;

    void begin(const PreviewFrame& next, Clock::time_point started)
    {
        queue.add(profileMs(next.dequeued, started));
        if (queue.enabled) {
            // 两次取帧间的替换归到上一帧，含线程调度时间。
            if (!displayed)
                startupDrops = next.skipped;
            else if (previousRedraw)
                redrawDrops += next.skipped - lastSkipped;
            lastSkipped = next.skipped;
        }
    }

    void complete(const PreviewFrame& next, Clock::time_point started,
                  Clock::time_point finished, bool osd, uint32_t sequence)
    {
        endToEnd.add(profileMs(next.dequeued, finished));
        const auto serviceMs = profileMs(started, finished);
        service.add(serviceMs);
        if (service.enabled) {
            previousRedraw = osd != 0;
            // 首帧为 modeset，第二次翻页起才有相邻事件可比较。
            if (displayed) {
                (osd ? redrawService : reuseService).add(serviceMs);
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
        ++displayed;
    }

    void reportDrops(const PreviewWorker& worker, bool boxes, bool asyncOsd, bool panel)
    {
        if (endToEnd.enabled || panel)
            std::printf("profile osd async=%d draws=%u boxes_mean=%.2f\n",
                        asyncOsd, redraws, redraws ? double(boxCount) / redraws : 0);
        if (endToEnd.enabled) {
            const auto& drops = worker.dropsDuring();
            std::printf("profile drops_at_replace idle=%u osd=%u process=%u flip=%u boxes=%d\n",
                        drops[PreviewWorker::Idle], drops[PreviewWorker::Osd], drops[PreviewWorker::Process],
                        drops[PreviewWorker::Flip] + drops[PreviewWorker::Commit] + drops[PreviewWorker::Wait], boxes);
            std::printf("profile flip_drops atomic=%u wait=%u other=%u\n",
                        drops[PreviewWorker::Commit], drops[PreviewWorker::Wait], drops[PreviewWorker::Flip]);
            std::printf("profile drops_by_previous_frame startup=%u redraw=%u reuse=%u\n",
                        startupDrops, redrawDrops, skipped - startupDrops - redrawDrops);
            std::printf("profile missed_vblanks redraw=%u reuse=%u invalid_intervals=%u\n",
                        missedRedraw, missedReuse, invalidIntervals);
        }
    }

    void report(const PreviewConfig& config, const StopEvent& stopRequested, double elapsed)
    {
        queue.print("main_queue");
        osdProfile.print("main_osd");
        osdRedraw.print("main_osd_redraw");
        osdReuse.print("main_osd_reuse");
        resultToFlip.print("osd_result_to_flip");
        redrawService.print("main_worker_redraw");
        reuseService.print("main_worker_reuse");
        processingProfile.print(config.path == PreviewPath::Rga ? "main_rga_sync" : "main_cpu_rotate");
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
                    config.path == PreviewPath::Rga && displayed ? processingTime / displayed : 0,
                    config.path == PreviewPath::Cpu && displayed ? processingTime / displayed : 0,
                    flips ? flipTime / flips : 0, percentile, stopRequested ? "signal" : "normal");
        std::puts("Preview finished; camera format restored");
        if (capture.count != displayed + skipped + errors)
            throw std::runtime_error("Preview frame accounting mismatch");
        if (errors || timeouts || capture.gaps || displayed == 0)
            throw std::runtime_error("Preview finished with capture errors, gaps or timeouts");
    }
};

// 串联采集、图像旋转、OSD 与翻页，并管理会话资源的退出顺序。
class PreviewPipeline {
    const PreviewConfig& config;
    DsiOutput& display;
    const StopEvent& stopRequested;
    V4L2Capture camera;
    std::unique_ptr<FrameProcessor> processor;
    PipelineStats stats;
    const bool rga, boxes, asyncOsd;
    OsdRenderer statusBar;
    std::array<DisplayBuffer, 3> layers;
    std::array<Clock::time_point, 3> published{};
    std::array<int64_t, 3> toggleUs{};
    int64_t drawnToggle = 0, shownToggle = 0;
    bool wasDetecting = false;
    Detections results;
    const Detections emptyResults{};
    std::optional<OsdWorker> painter;

    // 同步绘制使用双缓冲，独立绘制线程使用三缓冲。
    void prepareOsd()
    {
        // 未启用图层时跳过分配和初始化，预览仅输出视频。
        if (!config.osd) return;
        bool enabled = config.yolo;
        if (config.panel) {
            std::lock_guard<std::mutex> lock(config.panel->control);
            enabled = config.panel->detect;
        }
        for (int i = 0; i < (asyncOsd ? 3 : 2); ++i) {
            auto& buffer = layers[i];
            buffer = std::make_shared<FrameBuffer>(display.fd());
            buffer->allocateLinear(statusBar.width, statusBar.height, DRM_FORMAT_ARGB8888);
            buffer->pixels = buffer->mapPixels();
            statusBar.prepare(i, buffer->pixels, buffer->pitch, enabled);
        }
    }

    bool drawOsd(int slot, OsdWorker::Stats frameStats)
    {
        const auto begin = Clock::now();
        bool detecting = config.yolo;
        int64_t toggle = 0;
        if (config.panel) {
            std::lock_guard<std::mutex> lock(config.panel->control);
            detecting = config.panel->detect;
            toggle = config.panel->toggleUs;
        }
        const bool changed = wasDetecting != detecting || toggle != drawnToggle;
        drawnToggle = toggle;
        wasDetecting = detecting;
        // 开关状态变化时清除旧结果，避免显示上一轮检测框。
        if (changed) results = {};
        if (config.detector) config.detector->read(results);
        // 关闭检测后即使后台还有旧快照，也不交给绘制器显示。
        if (!detecting) results = {};
        const auto& input = boxes ? results : emptyResults;
        const bool updated = statusBar.update(slot, frameStats.captured, frameStats.displayed,
                                              frameStats.skipped, input, detecting, changed);
        (updated ? stats.osdRedraw : stats.osdReuse).add(profileMs(begin, Clock::now()));
        if (updated) {
            toggleUs[slot] = toggle;
            published[slot] = input.published;
            stats.boxCount += input.boxes.size();
            ++stats.redraws;
        }
        return updated;
    }

    void flip(PreviewWorker& worker, const DisplayBuffer& video, const DisplayBuffer& osd)
    {
        worker.stage(PreviewWorker::Flip);
        if (!stats.displayed) {
            // 首帧同步设置显示模式；后续帧改用异步提交和翻页确认。
            display.present(video, osd);
            return;
        }
        worker.stage(PreviewWorker::Commit);
        const auto submitted = Clock::now();
        display.submit(video, osd);
        const auto committed = Clock::now();
        worker.stage(PreviewWorker::Wait);
        display.waitFlip();
        const auto finished = Clock::now();
        stats.commit.add(profileMs(submitted, committed));
        stats.flipWait.add(profileMs(committed, finished));
        const auto ms = profileMs(submitted, finished);
        stats.flipTime += ms;
        if (!config.panel || stats.queue.enabled) stats.flipSamples.push_back(ms);
        ++stats.flips;
    }

    void render(PreviewWorker& worker, const PreviewFrame& next)
    {
        const auto started = Clock::now();
        stats.begin(next, started);
        worker.stage(PreviewWorker::Osd);
        int slot = -1;
        const OsdWorker::Stats info{next.captured, stats.displayed, next.skipped};
        if (painter) {
            // 独立绘制线程接收最新统计，首帧先使用预先准备的图层。
            painter->request(info);
            if (!stats.displayed) slot = 0;
        } else if (config.osd) {
            // 无独立绘制线程时，在显示流程内同步更新双缓冲图层。
            const int target = stats.osdUpdates % 2;
            if (drawOsd(target, info)) slot = target;
        }
        const auto processing = Clock::now();
        stats.osdProfile.add(profileMs(started, processing));
        worker.stage(PreviewWorker::Process);
        auto video = processor->process(next.frame, worker);
        const auto ms = profileMs(processing, Clock::now());
        stats.processingTime += ms;
        stats.processingProfile.add(ms);

        // 等视频处理完成后再取就绪图层，未完成时沿用当前扫描图层。
        if (painter && stats.displayed)
            slot = painter->take();
        // 丢弃开关切换前绘制的图层，防止旧状态覆盖新界面。
        if (slot >= 0 && stats.displayed && config.panel) {
            std::lock_guard<std::mutex> lock(config.panel->control);
            if (toggleUs[slot] != config.panel->toggleUs) {
                if (painter) painter->discard();
                slot = -1;
            }
        }
        // 两块视频缓冲都在用时，须等翻页完成才能覆盖旧帧。
        flip(worker, video, slot >= 0 ? layers[slot] : nullptr);
        const auto finished = Clock::now();
        if (slot >= 0) {
            ++stats.osdUpdates;
            if (stats.queue.enabled && toggleUs[slot] > shownToggle) {
                shownToggle = toggleUs[slot];
                const auto nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
                    finished.time_since_epoch()).count();
                std::printf("profile detector_toggle_to_flip_ms=%.3f\n", (nowUs - shownToggle) / 1000.);
            }
            if (published[slot] != Clock::time_point{})
                stats.resultToFlip.add(profileMs(published[slot], finished));
            if (painter && stats.displayed)
                painter->flipped();
        }
        stats.complete(next, started, finished, slot >= 0, display.flipSequence());
        worker.stage(PreviewWorker::Idle);
    }

    // 采集线程统一处理出队与回队，错误帧直接归还。
    void capture(PreviewWorker& worker, CameraFrame acquired, Clock::time_point deadline)
    {
        auto dequeued = Clock::now();
        while (true) {
            stats.capture.observe(acquired, config.sensorFps);
            if (acquired.flags & V4L2_BUF_FLAG_ERROR) {
                ++stats.errors;
                camera.requeue(acquired.index);
            } else {
                worker.submit(acquired, stats.capture.count, dequeued);
            }

            bool ready = false;
            const auto until = std::min(deadline, Clock::now() + std::chrono::seconds(1));
            while (!stopRequested && !ready) {
                worker.recycle();
                const auto ms = std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now()).count();
                if (ms <= 0) {
                    if (until < deadline) ++stats.timeouts;
                    break;
                }
                const auto status = camera.dequeue(acquired, ms, stopRequested.fd());
                if (status == DequeueResult::Stopped) break;
                ready = status == DequeueResult::FrameReady;
                if (ready) dequeued = Clock::now();
            }
            if (!ready)
                break;
        }
    }

public:
    PreviewPipeline(const PreviewConfig& config, DsiOutput& display, const StopEvent& stop)
        : config(config), display(display), stopRequested(stop),
          camera(captureConfig(config, display.width(), display.height())),
          processor(FrameProcessor::create(config, camera, display)),
          rga(config.path == PreviewPath::Rga),
          boxes(config.panel || (config.yolo && !(stats.queue.enabled && std::getenv("COURSE_PROFILE_NO_BOXES")))),
          asyncOsd(boxes && !(stats.queue.enabled && std::getenv("COURSE_PROFILE_SYNC_OSD"))),
          statusBar(rga ? "RGA" : "CPU", config.async, boxes,
                    display.width(), display.height(), config.panel)
    {
        prepareOsd();
    }

    ~PreviewPipeline()
    {
        // 命令行异常退出时也必须先停止图层扫描。
        if (!config.panel) {
            try { display.restore(); } catch (const std::exception& e) { std::fprintf(stderr, "%s\n", e.what()); }
        }
    }

    void run(AiqManager& aiq)
    {
        camera.start();
        aiq.streamStarted();
        const auto first = captureFrame(camera, stopRequested, aiq);
        if (!first) {
            // 预热期间收到停止请求时正常返回，不启动后续工作线程。
            if (stats.queue.enabled) std::fprintf(stderr, "profile stop_received warmup\n");
            return;
        }
        auto acquired = *first;
        // 停止副路后才能释放主路和 AIQ。
        struct DetectionSession {
            YoloDetector* detector;
            ~DetectionSession()
            {
                if (detector) {
                    try { detector->finish(); } catch (...) {}
                }
            }
        } detection{config.detector};
        // 主路预热完成后启动检测控制线程，实际开流仍受检测开关控制。
        if (config.detector) config.detector->start(config.selfPath, display.width(), display.height());
        // 预览统计从预热后的首帧开始。
        const auto start = Clock::now();
        // 交互预览等待用户停止；命令行预览按配置时长自动结束。
        const auto deadline = config.panel ? Clock::time_point::max() : start + std::chrono::seconds(config.seconds);
        const auto& format = camera.format();
        const auto& region = camera.crop();
        std::printf("mode=preview path=%s device=%s drm=%s crop=%d,%d,%u,%u\n",
                    rga ? "rga" : "cpu",
                    config.device.c_str(), config.drmDevice.c_str(),
                    region.left, region.top, region.width, region.height);
        std::printf("Source NV12 %ux%u stride=%u Y=%u UV=%u buffers=%zu\n",
                    format.width, format.height, format.stride, acquired.offsets[0], acquired.offsets[1],
                    camera.bufferCount());
        std::printf("async=%d osd=%d\n", config.async, config.osd);
        // 需要异步图层时才创建绘制线程，其余情况由显示线程绘制。
        if (asyncOsd)
            painter.emplace([this](int slot, OsdWorker::Stats info) { return drawOsd(slot, info); });
        // 注销回调后才允许销毁绘制线程。
        struct PanelConnection {
            PreviewPanel* panel;
            ~PanelConnection()
            {
                if (!panel) return;
                std::lock_guard<std::mutex> lock(panel->control);
                panel->redraw = {};
            }
        } connection{config.panel};
        if (config.panel && painter) {
            std::lock_guard<std::mutex> lock(config.panel->control);
            config.panel->redraw = [&] { painter->redraw(); };
        }
        PreviewWorker worker(camera, config.async, [&](const PreviewFrame& next) { render(worker, next); });
        capture(worker, acquired, deadline);
        if (stopRequested && stats.queue.enabled) std::fprintf(stderr, "profile stop_received preview\n");
        if (config.detector) config.detector->enable(false);
        // 先等显示与绘制任务退出，再销毁它们引用的资源。
        stats.skipped = worker.finish();
        if (painter) painter->finish();
        stats.reportDrops(worker, boxes, asyncOsd, config.panel != nullptr);
        if (config.detector) {
            config.detector->finish();
            detection.detector = nullptr;
        }
        if (!config.panel) display.restore();
        processor.reset();
        const auto end = Clock::now();
        camera.close();
        statusBar.printProfile();
        stats.report(config, stopRequested, std::chrono::duration<double>(end - start).count());
    }
};
}

void displayStandby(DsiOutput& display, const uint8_t* pixels, uint32_t pitch, const StopEvent& stop)
{
    auto background = std::make_shared<FrameBuffer>(display.fd());
    auto panel = std::make_shared<FrameBuffer>(display.fd());
    background->allocateLinear(display.width(), display.height(), DRM_FORMAT_NV12);
    background->clear();
    panel->allocateLinear(display.width(), display.height(), DRM_FORMAT_ARGB8888);
    panel->pixels = panel->mapPixels();
    for (unsigned y = 0; y < display.height(); ++y)
        std::memcpy(panel->pixels + y * panel->pitch, pixels + y * pitch, display.width() * 4);
    display.present(background, panel);
    // 待机画面无需重复提交，阻塞等待切换或退出通知。
    pollfd wake{stop.fd(), POLLIN, 0};
    while (poll(&wake, 1, -1) < 0)
        if (errno != EINTR) throw std::system_error(errno, std::generic_category(), "Standby");
}

void displayStream(const PreviewConfig& config, DsiOutput& display, AiqManager& aiq, const StopEvent& stop)
{
    PreviewPipeline pipeline(config, display, stop);
    pipeline.run(aiq);
}
