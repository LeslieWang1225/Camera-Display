#include "yolo_detector.hpp"
#include "detection_tracker.hpp"
#include "pipeline_profile.hpp"
#include "preview_worker.hpp"
#include "capture/capture_stats.hpp"
#include "postprocess.h"
#include <rga/im2d.hpp>
#include <rga/rga.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace {
using Clock = std::chrono::steady_clock;
constexpr unsigned side = yolo::side, height = 360, padding = (side - height) / 2;

void check(bool ok, const char* operation)
{
    if (!ok)
        throw std::runtime_error(operation);
}

struct Detector {
    rknn_context ctx{};
    std::string labels[yolo::classes];
    rknn_tensor_attr input{}, outputs[yolo::outputCount]{};
    rknn_tensor_mem* rgb = nullptr;
    rga_buffer_handle_t target = 0;
    PipelineProfile import, release, rga, inference, post;
    std::vector<rga_buffer_handle_t> sources;

    void releaseSources(bool measure)
    {
        for (auto& handle : sources) {
            if (handle) {
                const auto releasing = Clock::now();
                releasebuffer_handle(handle);
                handle = 0;
                if (measure)
                    release.add(profileMs(releasing, Clock::now()));
            }
        }
        sources.clear();
    }

    ~Detector()
    {
        releaseSources(false);
        if (target)
            releasebuffer_handle(target);
        if (rgb)
            rknn_destroy_mem(ctx, rgb);
        if (ctx)
            rknn_destroy(ctx);
    }

    void start()
    {
        std::ifstream file("model/coco_80_labels_list.txt");
        for (auto& label : labels)
            check(std::getline(file, label) && !label.empty(), "Missing COCO labels");
        char path[] = "model/yolov8n.rknn";
        rknn_input_output_num io{};
        check(rknn_init(&ctx, path, 0, 0, nullptr) == 0, "Load YOLOv8n");
        check(rknn_query(ctx, RKNN_QUERY_IN_OUT_NUM, &io, sizeof(io)) == 0 &&
              io.n_input == 1 && io.n_output == yolo::outputCount, "Model layout");
        check(rknn_query(ctx, RKNN_QUERY_INPUT_ATTR, &input, sizeof(input)) == 0 &&
              input.fmt == RKNN_TENSOR_NHWC && input.n_dims == 4 &&
              input.dims[0] == 1 && input.dims[1] == side &&
              input.dims[2] == side && input.dims[3] == 3 && input.w_stride == side &&
              input.size_with_stride == side * side * 3, "RGB layout");
        for (unsigned i = 0; i < yolo::outputCount; ++i) {
            auto& attr = outputs[i];
            attr.index = i;
            const unsigned channels[] = {64, yolo::classes, 1};
            check(rknn_query(ctx, RKNN_QUERY_OUTPUT_ATTR, &attr, sizeof(attr)) == 0 &&
                  attr.type == RKNN_TENSOR_INT8 && attr.fmt == RKNN_TENSOR_NCHW &&
                  attr.n_dims == 4 && attr.dims[0] == 1 && attr.scale > 0 &&
                  attr.dims[1] == channels[i % 3] && attr.dims[2] == (80u >> (i / 3)) &&
                  attr.dims[3] == attr.dims[2], "Detection head layout");
        }
        // RGA 直接写入 RKNN 输入，左右灰边只初始化一次。
        input.type = RKNN_TENSOR_UINT8;
        input.pass_through = 0;
        rgb = rknn_create_mem2(ctx, input.size_with_stride, RKNN_FLAG_MEMORY_NON_CACHEABLE);
        check(rgb && rgb->virt_addr && rknn_set_io_mem(ctx, rgb, &input) == 0, "Bind RKNN memory");
        std::memset(rgb->virt_addr, 114, side * side * 3);
        target = importbuffer_fd(rgb->fd, side, side, RK_FORMAT_RGB_888);
        check(target != 0, "RGA import target");
    }

    void prepare(const CameraFrame& frame, const CaptureFormat& format)
    {
        check(!frame.offsets[0] && frame.offsets[1] == format.stride * height, "NV12 layout");
        // 同一采集会话中，V4L2 槽位和导出的 DMA-BUF 一一对应。
        auto& handle = sources.at(frame.index);
        if (!handle) {
            const auto importing = Clock::now();
            handle = importbuffer_fd(frame.dmaFd, format.stride, height, RK_FORMAT_YCbCr_420_SP);
            import.add(profileMs(importing, Clock::now()));
            check(handle != 0, "RGA import source");
        }
        auto src = wrapbuffer_handle(handle, side, height, RK_FORMAT_YCbCr_420_SP, format.stride, height);
        auto dst = wrapbuffer_handle(target, side, side, RK_FORMAT_RGB_888, side, side);
        dst.color_space_mode = IM_YUV_TO_RGB_BT601_FULL;
        const auto submitting = Clock::now();
        auto rc = improcess(src, dst, {}, {0, 0, side, height}, {padding, 0, height, side}, {},
                            IM_SYNC | IM_HAL_TRANSFORM_ROT_270);
        rga.add(profileMs(submitting, Clock::now()));
        check(rc == IM_STATUS_SUCCESS, imStrError(rc));
    }

    std::vector<Detection> detect()
    {
        rknn_output tensors[yolo::outputCount]{};
        for (unsigned i = 0; i < yolo::outputCount; ++i)
            tensors[i].index = i;
        const auto running = Clock::now();
        check(rknn_run(ctx, nullptr) == 0 && rknn_outputs_get(ctx, yolo::outputCount, tensors, nullptr) == 0, "Run RKNN");
        const auto decoding = Clock::now();
        inference.add(profileMs(running, decoding));
        // 去除补边并还原到竖屏坐标。
        yolo::Results result;
        yolo::decode(outputs, tensors, padding, result);
        check(rknn_outputs_release(ctx, yolo::outputCount, tensors) == 0, "Release RKNN outputs");
        std::vector<Detection> boxes;
        boxes.reserve(result.count);
        for (int i = 0; i < result.count; ++i) {
            const auto& b = result.boxes[i];
            Detection item{std::clamp(b.left, 0, 1079), std::clamp(b.top, 0, 1919),
                           std::clamp(b.right, 0, 1079), std::clamp(b.bottom, 0, 1919),
                           b.score, labels[b.classId]};
            if (item.left < item.right && item.top < item.bottom)
                boxes.push_back(std::move(item));
        }
        post.add(profileMs(decoding, Clock::now()));
        return boxes;
    }
};
}

YoloDetector::~YoloDetector()
{
    stop_ = true;
    if (thread_.joinable())
        thread_.join();
}

void YoloDetector::start()
{
    thread_ = std::thread([this] {
        try {
            run();
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex_);
            error_ = std::current_exception();
        }
    });
}

bool YoloDetector::read(Detections& result)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (error_)
        std::rethrow_exception(error_);
    if (result.generation == latest_.generation)
        return false;
    result = latest_;
    return true;
}

void YoloDetector::finish()
{
    stop_ = true;
    thread_.join();
    if (error_)
        std::rethrow_exception(error_);
}

void YoloDetector::run()
{
    CaptureConfig config;
    config.device = "/dev/video1";
    config.width = side;
    config.height = height;
    config.bufferCount = 6;
    V4L2Capture camera(config);
    Detector detector;
    detector.start();
    detector.sources.resize(camera.bufferCount());
    unsigned samples = 0;
    double prepareMs = 0, detectMs = 0;
    unsigned hits = 0;
    DetectionTracker tracker;
    const auto started = Clock::now();
    CaptureStats capture;
    PreviewWorker worker(camera, true, [&](const PreviewFrame& next) {
        const auto& frame = next.frame;
        const auto begin = Clock::now();
        detector.prepare(frame, camera.format());
        // 同步 RGA 已写入独立的 RKNN 输入，源帧可归还。
        worker.release(frame.index);
        const auto ready = Clock::now();
        auto boxes = detector.detect();
        prepareMs += std::chrono::duration<double, std::milli>(ready - begin).count();
        detectMs += std::chrono::duration<double, std::milli>(Clock::now() - ready).count();
        ++samples;
        if (!boxes.empty()) ++hits;
        auto tracked = tracker.update(boxes);
        std::lock_guard<std::mutex> lock(mutex_);
        latest_ = {samples, std::move(tracked), Clock::now()};
    });

    camera.start();
    while (!stop_) {
        CameraFrame frame{};
        DequeueResult status;
        do {
            status = camera.dequeue(frame, 1500);
        } while (status == DequeueResult::Again && !stop_);
        if (stop_ && status != DequeueResult::FrameReady)
            break;
        check(status == DequeueResult::FrameReady && !(frame.flags & V4L2_BUF_FLAG_ERROR),
              "Selfpath capture");
        capture.observe(frame);
        worker.recycle();
        worker.submit(frame, capture.count, Clock::now());
    }
    const auto skipped = worker.finish();
    const auto seconds = std::chrono::duration<double>(Clock::now() - started).count();
    detector.releaseSources(true);
    camera.close();
    detector.import.print("ai_dma_import");
    detector.release.print("ai_dma_release");
    detector.rga.print("ai_rga_sync");
    detector.inference.print("ai_rknn_outputs");
    detector.post.print("ai_postprocess");
    std::printf("yolo samples=%u hits=%u gaps=%llu fps=%.2f prepare_ms=%.3f detect_ms=%.3f\n",
                samples, hits, static_cast<unsigned long long>(capture.gaps), seconds ? samples / seconds : 0,
                samples ? prepareMs / samples : 0, samples ? detectMs / samples : 0);
    std::printf("selfpath captured=%u skipped=%u gaps=%llu capture_fps=%.2f\n",
                capture.count, skipped, static_cast<unsigned long long>(capture.gaps), capture.fps());
    std::printf("tracking raw_class_changes=%u displayed_class_changes=%u\n",
                tracker.rawChanges(), tracker.labelChanges());
}
