#include "yolo_detector.hpp"
#include "detection_tracker.hpp"
#include "pipeline_profile.hpp"
#include "capture/v4l2_capture.hpp"
#include "capture/capture_stats.hpp"
#include "yolo_decoder.hpp"
#include "rknn_api.h"
#include <rga/im2d.hpp>
#include <rga/rga.h>

#include <optional>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <stdexcept>

namespace {
using Clock = std::chrono::steady_clock;
constexpr unsigned side = yolo::side, height = 360, padding = (side - height) / 2;

void check(bool ok, const char* operation)
{
    if (!ok)
        throw std::runtime_error(operation);
}

}

// 模型及双槽张量跨检测会话复用，采集源句柄按会话释放。
struct YoloDetector::Model {
    // 每槽独立持有上下文和输入输出，供流水线交替使用。
    struct Slot {
        rknn_context ctx{};
        rknn_tensor_mem* rgb = nullptr;
        rga_buffer_handle_t target = 0;
        rknn_tensor_mem* outputs[yolo::outputCount]{};
        std::vector<int8_t> storage[yolo::outputCount];
        yolo::Tensors data{};

        ~Slot()
        {
            if (target) releasebuffer_handle(target);
            if (rgb) rknn_destroy_mem(ctx, rgb);
            for (auto* mem : outputs)
                if (mem) rknn_destroy_mem(ctx, mem);
            if (ctx) rknn_destroy(ctx);
        }
    };
    std::unique_ptr<Slot> slots[2];
    std::string labels[yolo::classes];
    bool native = false;
    std::unique_ptr<yolo::Decoder> decoder;
    std::vector<Detection> boxes;
    PipelineProfile import, release, rga, inference, syncOutput, get, outRelease, post;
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

    ~Model()
    {
        releaseSources(false);
    }

    void start()
    {
        // 模型与标签相对可执行文件定位，不依赖当前工作目录。
        char exe[PATH_MAX];
        const auto size = readlink("/proc/self/exe", exe, sizeof(exe));
        check(size > 0 && size < PATH_MAX, "Resolve executable");
        const std::string name(exe, size);
        const auto dir = name.substr(0, name.rfind('/') + 1) + "model/";
        std::ifstream file(dir + "coco_80_labels_list.txt");
        for (auto& label : labels)
            check(std::getline(file, label) && !label.empty(), "Missing COCO labels");
        auto path = dir + "yolov8n.rknn";
        try {
            // 优先读取原生输出，布局不兼容时回退到预分配 NCHW。
            initialize(path, true);
        } catch (const std::runtime_error& e) {
            std::fprintf(stderr, "RKNN native unavailable (%s), using preallocated NCHW\n", e.what());
            slots[1].reset();
            slots[0].reset();
            initialize(path, false);
        }
        boxes.reserve(std::size(yolo::Results{}.boxes));
    }

    void initialize(std::string& path, bool useNative)
    {
        native = useNative;
        const unsigned flags = native ? RKNN_FLAG_DISABLE_FLUSH_INPUT_MEM_CACHE |
                                        RKNN_FLAG_DISABLE_FLUSH_OUTPUT_MEM_CACHE : 0;
        slots[0] = std::make_unique<Slot>();
        slots[1] = std::make_unique<Slot>();
        auto& ctx = slots[0]->ctx;
        rknn_input_output_num io{};
        rknn_tensor_attr input{}, outputs[yolo::outputCount]{};
        check(rknn_init(&ctx, path.data(), 0, flags, nullptr) == 0, "Load YOLOv8n");
        check(rknn_query(ctx, RKNN_QUERY_IN_OUT_NUM, &io, sizeof(io)) == 0 &&
              io.n_input == 1 && io.n_output == yolo::outputCount, "Model layout");
        check(rknn_query(ctx, RKNN_QUERY_INPUT_ATTR, &input, sizeof(input)) == 0 &&
              input.fmt == RKNN_TENSOR_NHWC && input.n_dims == 4 &&
              input.dims[0] == 1 && input.dims[1] == side &&
              input.dims[2] == side && input.dims[3] == 3 && input.w_stride == side &&
              input.size_with_stride == side * side * 3, "RGB layout");
        yolo::Quantizations quant{};
        for (unsigned i = 0; i < yolo::outputCount; ++i) {
            auto& attr = outputs[i];
            attr.index = i;
            const unsigned channels[] = {64, yolo::classes, 1};
            check(rknn_query(ctx, RKNN_QUERY_OUTPUT_ATTR, &attr, sizeof(attr)) == 0 &&
                  attr.type == RKNN_TENSOR_INT8 && attr.fmt == RKNN_TENSOR_NCHW &&
                  attr.n_dims == 4 && attr.dims[0] == 1 && attr.scale > 0 &&
                  attr.qnt_type == RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC &&
                  attr.n_elems == attr.dims[1] * attr.dims[2] * attr.dims[3] &&
                  attr.dims[1] == channels[i % 3] && attr.dims[2] == (80u >> (i / 3)) &&
                  attr.dims[3] == attr.dims[2], "Detection head layout");
            quant[i] = {attr.zp, attr.scale};
            if (!native) continue;
            rknn_tensor_attr n{};
            n.index = i;
            // 仅直接读取紧排的八通道块，单通道分数图可能补齐到 16。
            check(rknn_query(ctx, RKNN_QUERY_NATIVE_OUTPUT_ATTR, &n, sizeof(n)) == 0 &&
                  n.fmt == RKNN_TENSOR_NC1HWC2 && n.type == attr.type &&
                  n.qnt_type == attr.qnt_type && n.zp == attr.zp && n.scale == attr.scale &&
                  n.n_dims == 5 && n.dims[0] == 1 && n.dims[4] == 8 &&
                  n.dims[1] * 8 >= attr.dims[1] && n.dims[2] == attr.dims[2] &&
                  n.dims[3] == attr.dims[3] && (!n.w_stride || n.w_stride == n.dims[3]) &&
                  n.size_with_stride == n.dims[1] * n.dims[2] * n.dims[3] * 8,
                  "Native output layout");
            attr = n;
        }
        decoder = std::make_unique<yolo::Decoder>(quant, native ? yolo::Layout::Nc1hwc2x8 :
                                                                  yolo::Layout::Nchw);
        input.type = RKNN_TENSOR_UINT8;
        input.pass_through = 0;
        // 两个上下文固定绑定各自的张量，避免逐帧重绑。
        if (native)
            check(rknn_dup_context(&ctx, &slots[1]->ctx) == 0, "Duplicate context");
        else
            check(rknn_init(&slots[1]->ctx, path.data(), 0, 0, nullptr) == 0, "Load fallback context");
        for (auto& slot : slots) {
            bindInput(*slot, input);
            for (int i = 0; i < yolo::outputCount; ++i) {
                auto attr = outputs[i];
                if (native) {
                    auto& mem = slot->outputs[i];
                    mem = rknn_create_mem2(slot->ctx, attr.size_with_stride, RKNN_FLAG_MEMORY_CACHEABLE);
                    check(mem && mem->virt_addr && rknn_set_io_mem(slot->ctx, mem, &attr) == 0,
                          "Bind native output");
                    slot->data[i] = static_cast<const int8_t*>(mem->virt_addr);
                } else {
                    slot->storage[i].resize(attr.n_elems);
                    slot->data[i] = slot->storage[i].data();
                }
            }
        }
        std::printf("yolo output=%s contexts=2\n", native ? "NC1HWC2-8" : "NCHW-prealloc");
    }

    static void bindInput(Slot& slot, rknn_tensor_attr input)
    {
        auto& rgb = slot.rgb;
        rgb = rknn_create_mem2(slot.ctx, input.size_with_stride, RKNN_FLAG_MEMORY_NON_CACHEABLE);
        check(rgb && rgb->virt_addr && rknn_set_io_mem(slot.ctx, rgb, &input) == 0, "Bind RKNN input");
        // RGA 只写有效区，左右灰边初始化一次。
        dma_buf_sync sync{DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE};
        check(ioctl(rgb->fd, DMA_BUF_IOCTL_SYNC, &sync) == 0, "Sync input start");
        std::memset(rgb->virt_addr, 114, side * side * 3);
        sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
        check(ioctl(rgb->fd, DMA_BUF_IOCTL_SYNC, &sync) == 0, "Sync input end");
        slot.target = importbuffer_fd(rgb->fd, side, side, RK_FORMAT_RGB_888);
        check(slot.target != 0, "RGA import target");
    }

    void prepare(int index, const CameraFrame& frame, const CaptureFormat& format)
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
        auto dst = wrapbuffer_handle(slots[index]->target, side, side, RK_FORMAT_RGB_888, side, side);
        dst.color_space_mode = IM_YUV_TO_RGB_BT601_FULL;
        const auto submitting = Clock::now();
        // 横向副路旋转为竖向有效区，灰边补齐到正方形输入。
        auto rc = improcess(src, dst, {}, {0, 0, side, height}, {padding, 0, height, side}, {},
                            IM_SYNC | IM_HAL_TRANSFORM_ROT_270);
        rga.add(profileMs(submitting, Clock::now()));
        check(rc == IM_STATUS_SUCCESS, imStrError(rc));
    }

    void infer(int index)
    {
        auto& slot = *slots[index];
        const auto ctx = slot.ctx;
        const auto running = Clock::now();
        check(rknn_run(ctx, nullptr) == 0, "Run RKNN");
        const auto ran = Clock::now();
        inference.add(profileMs(running, ran));
        if (native) {
            // 禁用自动刷缓存后，发布给解码线程前必须同步每个输出。
            for (auto* mem : slot.outputs)
                check(rknn_mem_sync(ctx, mem, RKNN_MEMORY_SYNC_FROM_DEVICE) == 0, "Sync output");
            syncOutput.add(profileMs(ran, Clock::now()));
            return;
        }
        rknn_output tensors[yolo::outputCount]{};
        for (int i = 0; i < yolo::outputCount; ++i) {
            tensors[i].index = i;
            tensors[i].is_prealloc = 1;
            tensors[i].buf = slot.storage[i].data();
            tensors[i].size = slot.storage[i].size();
        }
        check(rknn_outputs_get(ctx, yolo::outputCount, tensors, nullptr) == 0, "Get RKNN outputs");
        const auto fetched = Clock::now();
        check(rknn_outputs_release(ctx, yolo::outputCount, tensors) == 0, "Release RKNN outputs");
        get.add(profileMs(ran, fetched));
        outRelease.add(profileMs(fetched, Clock::now()));
    }

    const std::vector<Detection>& decode(int index, const yolo::Transform& transform)
    {
        const auto decoding = Clock::now();
        yolo::Results result;
        decoder->decode(slots[index]->data, transform, result);
        post.add(profileMs(decoding, Clock::now()));
        boxes.clear();
        for (int i = 0; i < result.count; ++i) {
            const auto& b = result.boxes[i];
            boxes.push_back({b.left, b.top, b.right, b.bottom, b.score, labels[b.classId]});
        }
        return boxes;
    }
};

YoloDetector::YoloDetector() = default;

YoloDetector::~YoloDetector()
{
    if (thread_.joinable()) {
        try { finish(); } catch (...) {}
    }
}

void YoloDetector::enable(bool on)
{
    std::lock_guard<std::mutex> lock(mutex_);
    enabled_ = on;
    // 开关变化后立即清空已发布结果，避免继续展示旧检测框。
    latest_ = {};
    if (!on) {
        // 关闭只结束当前采集与推理会话，控制线程仍可等待下次开启。
        if (!stop_) stoppedAt_ = Clock::now();
        stop_.request();
    }
    // 开启时唤醒控制线程；关闭时让等待者重新检查状态。
    wake_.notify_one();
}

// 控制线程等待启用通知，每次启用建立独立的副路采集会话。
void YoloDetector::start(const std::string& device, int targetWidth, int targetHeight)
{
    width_ = targetWidth;
    height_ = targetHeight;
    closing_ = false;
    error_ = nullptr;
    thread_ = std::thread([this, device] {
        try {
            std::unique_lock<std::mutex> lock(mutex_);
            for (;;) {
                wake_.wait(lock, [&] { return enabled_ || closing_; });
                // finish 请求彻底退出；普通关闭则在本轮结束后回到等待。
                if (closing_) return;
                // 每次重新开启前清除上一轮停止事件，再启动副路。
                stop_.reset();
                lock.unlock();
                run(device);
                lock.lock();
                if (std::getenv("COURSE_PROFILE"))
                    std::printf("profile detector_drained_ms=%.3f\n", profileMs(stoppedAt_, Clock::now()));
            }
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex_);
            error_ = std::current_exception();
        }
    });
}

void YoloDetector::read(Detections& result)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (error_)
        std::rethrow_exception(error_);
    if (result.generation != latest_.generation)
        result = latest_;
}

void YoloDetector::finish()
{
    if (!thread_.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // 同时唤醒空闲控制线程与正在采集的线程，确保两种状态都能退出。
        closing_ = true;
        if (!stop_) stoppedAt_ = Clock::now();
        stop_.request();
    }
    wake_.notify_one();
    thread_.join();
    if (error_)
        std::rethrow_exception(error_);
}

void YoloDetector::run(const std::string& device)
{
    CaptureConfig config;
    config.device = device;
    config.width = side;
    config.height = height;
    config.bufferCount = 6;
    V4L2Capture camera(config);
    if (!model_) {
        // 首次开启才加载模型，后续开启复用模型和张量资源。
        auto model = std::make_unique<Model>();
        model->start();
        model_ = std::move(model);
        std::puts("yolo model loaded");
    }
    // 模型加载期间若收到关闭请求，直接退出，不再启动采集流。
    if (stop_) return;
    auto& detector = *model_;
    detector.import.reset();
    detector.release.reset();
    detector.rga.reset();
    detector.inference.reset();
    detector.post.reset();
    detector.syncOutput.reset();
    detector.get.reset();
    detector.outRelease.reset();
    struct Sources {
        Model& model;
        ~Sources() { model.releaseSources(false); }
    } sources{detector};
    detector.sources.resize(camera.bufferCount());
    unsigned samples = 0;
    double prepareMs = 0, detectMs = 0;
    unsigned runs = 0;
    unsigned hits = 0;
    const yolo::Transform transform{width_, height_, padding, 0,
                                    float(width_) / height, float(height_) / side};
    DetectionTracker tracker;
    const auto started = Clock::now();
    CaptureStats capture;
    PipelineProfile age;
    struct Job {
        int index;
        Clock::time_point dequeued;
    };
    std::mutex gate;
    std::condition_variable changed;
    // pending 等待 NPU 推理，ready 等待 CPU 解码；均只保存一个任务。
    std::optional<Job> pending, ready;
    std::exception_ptr failure;
    auto fail = [&] {
        std::lock_guard<std::mutex> lock(gate);
        if (!failure) failure = std::current_exception();
        stop_.request();
        changed.notify_all();
    };
    auto infer = [&] {
        try {
            std::unique_lock<std::mutex> lock(gate);
            while (true) {
                // CPU 取走前一组后，才允许写另一组。两个槽严格交替。
                changed.wait(lock, [&] { return stop_ || (pending && !ready); });
                if (stop_) return;
                const auto job = *pending;
                pending.reset();
                lock.unlock();
                const auto begin = Clock::now();
                detector.infer(job.index);
                ++runs;
                detectMs += profileMs(begin, Clock::now());
                lock.lock();
                ready = job;
                changed.notify_all();
            }
        } catch (...) { fail(); }
    };
    auto decode = [&] {
        try {
            std::unique_lock<std::mutex> lock(gate);
            while (true) {
                changed.wait(lock, [&] { return stop_ || ready; });
                if (stop_) return;
                const auto job = *ready;
                ready.reset();
                changed.notify_all();
                lock.unlock();
                const auto& boxes = detector.decode(job.index, transform);
                ++samples;
                if (!boxes.empty()) ++hits;
                auto tracked = tracker.update(boxes);
                {
                    std::lock_guard<std::mutex> publish(mutex_);
                    if (stop_) return;
                    // 仅发布结果快照，显示线程无需等待推理完成。
                    latest_ = {samples, std::move(tracked), Clock::now()};
                    age.add(profileMs(job.dequeued, latest_.published));
                }
                lock.lock();
            }
        } catch (...) { fail(); }
    };

    camera.start();
    std::thread npu(infer), cpu;
    unsigned skipped = 0;
    try {
        cpu = std::thread(decode);
        int next = 0;
        for (;;) {
            CameraFrame frame{};
            const auto status = camera.dequeue(frame, 2000, stop_.fd());
            if (status == DequeueResult::Again) continue;
            // 等待期间控制线程可能已请求停流。
            if (status == DequeueResult::Stopped || stop_) break;
            check(status == DequeueResult::FrameReady && !(frame.flags & V4L2_BUF_FLAG_ERROR),
                  "Selfpath capture");
            const auto begin = Clock::now();
            capture.observe(frame);
            {
                std::lock_guard<std::mutex> lock(gate);
                // 只替换 NPU 尚未领取的输入，RGA 写完后再发布。
                if (pending) {
                    next = pending->index;
                    pending.reset();
                    ++skipped;
                }
            }
            detector.prepare(next, frame, camera.format());
            camera.requeue(frame.index);
            prepareMs += profileMs(begin, Clock::now());
            {
                std::lock_guard<std::mutex> lock(gate);
                pending = Job{next, begin};
                next ^= 1;
            }
            changed.notify_all();
        }
    } catch (...) { fail(); }
    const auto stopped = Clock::now();
    {
        std::lock_guard<std::mutex> lock(gate);
        stop_.request();
        changed.notify_all();
    }
    // 两个工作线程退出后，才释放采集源和输出资源。
    npu.join();
    if (cpu.joinable()) cpu.join();
    if (failure) std::rethrow_exception(failure);
    if (std::getenv("COURSE_PROFILE")) {
        std::lock_guard<std::mutex> lock(mutex_);
        std::printf("profile detector_wake_ms=%.3f\n", profileMs(stoppedAt_, stopped));
    }
    const auto seconds = std::chrono::duration<double>(Clock::now() - started).count();
    detector.releaseSources(true);
    camera.close();
    detector.import.print("ai_dma_import");
    detector.release.print("ai_dma_release");
    detector.rga.print("ai_rga_sync");
    detector.inference.print("ai_rknn_run");
    detector.syncOutput.print("ai_output_sync");
    age.print("ai_dequeue_to_result");
    detector.get.print("ai_outputs_get");
    detector.outRelease.print("ai_outputs_release");
    detector.post.print("ai_postprocess");
    std::printf("yolo samples=%u hits=%u gaps=%llu fps=%.2f prepare_ms=%.3f detect_ms=%.3f\n",
                samples, hits, static_cast<unsigned long long>(capture.gaps), seconds ? samples / seconds : 0,
                capture.count ? prepareMs / capture.count : 0, runs ? detectMs / runs : 0);
    std::printf("selfpath captured=%u skipped=%u gaps=%llu capture_fps=%.2f\n",
                capture.count, skipped, static_cast<unsigned long long>(capture.gaps), capture.fps());
    std::printf("tracking raw_class_changes=%u displayed_class_changes=%u\n",
                tracker.rawChanges(), tracker.labelChanges());
}
