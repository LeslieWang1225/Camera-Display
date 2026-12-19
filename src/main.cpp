#include "display/display_preview.hpp"
#include "capture/capture_stats.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace {
static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> stopRequested{false};
void requestStop(int) { stopRequested = true; }

void usage()
{
    std::cout << "Interactive preview: camera_app --ui\n";
    std::cout << "Usage: camera_app [--mode capture] [--device PATH] [--width N] [--height N]\n"
                 "                  [--frames N] [--duration SECONDS] [--save-frame PATH]\n"
                 "                  [--crop LEFT,TOP,WIDTH,HEIGHT]\n"
                 "       camera_app --mode preview [--path rga|dmabuf-direct|cpu] [--async] [--osd] [--yolo] [--device PATH]\n"
                 "                  [--drm-device PATH] [--duration SECONDS] [--crop LEFT,TOP,WIDTH,HEIGHT]\n";
}

uint32_t number(const std::string& value, bool allowZero = false)
{
    // 先校验十进制文本，避免无符号转换接受负号。
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument("Invalid number: " + value);
    const auto parsed = std::stoull(value);
    if ((!allowZero && parsed == 0) || parsed > std::numeric_limits<int32_t>::max())
        throw std::out_of_range("Number out of range: " + value);
    return static_cast<uint32_t>(parsed);
}

v4l2_rect cropRect(const std::string& value)
{
    // 左、上坐标允许为零，宽、高必须为正数。
    std::istringstream parts(value);
    std::array<uint32_t, 4> fields{};
    for (unsigned index = 0; index < fields.size(); ++index) {
        std::string field;
        if (!std::getline(parts, field, ','))
            throw std::invalid_argument("Crop requires LEFT,TOP,WIDTH,HEIGHT");
        fields[index] = number(field, index < 2);
    }
    if (value.back() == ',' || parts.peek() != EOF)
        throw std::invalid_argument("Crop requires LEFT,TOP,WIDTH,HEIGHT");
    return {static_cast<int32_t>(fields[0]), static_cast<int32_t>(fields[1]), fields[2], fields[3]};
}

PreviewPath previewPath(const std::string& value)
{
    if (value == "dmabuf-direct") return PreviewPath::DmaBufDirect;
    if (value == "rga") return PreviewPath::Rga;
    if (value == "cpu") return PreviewPath::Cpu;
    throw std::invalid_argument("Unknown preview path: " + value);
}

struct Options {
    CaptureConfig config;
    uint32_t frames = 0;
    uint32_t seconds = 0;
    std::string sample;
    PreviewConfig preview;
    bool previewMode = false;
};

Options parse(int argc, char** argv)
{
    Options options;
    bool captureSizeSet = false, previewOptionsSet = false;
    for (int index = 1; index < argc; ++index) {
        const std::string key = argv[index];
        if (key == "--yolo") {
            previewOptionsSet = true;
            options.preview.yolo = options.preview.osd = options.preview.async = true;
            continue;
        }
        if (key == "--async" || key == "--osd") {
            previewOptionsSet = true;
            if (key == "--async")
                options.preview.async = true;
            else
                options.preview.osd = true;
            continue;
        }
        if (index + 1 == argc)
            throw std::invalid_argument("Missing value for " + key);
        const std::string value = argv[++index];
        if (key == "--width") {
            options.config.width = number(value);
            captureSizeSet = true;
        } else if (key == "--height") {
            options.config.height = number(value);
            captureSizeSet = true;
        } else if (key == "--frames")
            options.frames = number(value);
        else if (key == "--duration")
            options.seconds = number(value);
        else if (key == "--device")
            options.config.device = value;
        else if (key == "--save-frame")
            options.sample = value;
        else if (key == "--crop") {
            options.config.crop = cropRect(value);
            options.config.useCrop = true;
        } else if (key == "--mode" && (value == "capture" || value == "preview")) {
            options.previewMode = value == "preview";
        } else if (key == "--path") {
            options.preview.path = previewPath(value);
            previewOptionsSet = true;
        } else if (key == "--drm-device") {
            options.preview.drmDevice = value;
            previewOptionsSet = true;
        } else {
            throw std::invalid_argument("Unsupported option: " + key + " " + value);
        }
    }
    // 预览输出由 DSI 模式决定，采集模式可单独设置宽高和帧数。
    if (options.previewMode) {
        if (options.frames || !options.sample.empty() || captureSizeSet)
            throw std::invalid_argument("Preview uses the native DSI size; use --duration and --crop");
        if (options.preview.yolo && (options.preview.path != PreviewPath::Rga ||
                                     options.config.device != "/dev/video0"))
            throw std::invalid_argument("--yolo requires --path rga and /dev/video0");
        options.preview.device = options.config.device;
        if (options.seconds) options.preview.seconds = static_cast<int>(options.seconds);
        if (options.config.useCrop && options.preview.path == PreviewPath::Rga)
            throw std::invalid_argument("--path rga uses the full sensor view; omit --crop");
        if (options.config.useCrop)
            options.preview.crop = options.config.crop;
    } else if (previewOptionsSet) {
        throw std::invalid_argument("--path, --drm-device, --async, --osd and --yolo require preview mode");
    }
    if (!options.frames && !options.seconds)
        options.seconds = 10;
    if ((options.config.width | options.config.height) % 2)
        throw std::invalid_argument("NV12 requires even width and height");
    return options;
}

int runCapture(const Options& options)
{
    using Clock = std::chrono::steady_clock;
    V4L2Capture camera(options.config);
    const auto& format = camera.format();
    const auto& crop = camera.crop();
    std::cout << options.config.device << ' ' << format.width << 'x' << format.height
              << " NV12 stride=" << format.stride << " sizeimage=" << format.sizeImage
              << " memory_planes=1 exported_buffers=" << camera.bufferCount()
              << " colorspace=" << format.colorspace << " ycbcr=" << format.ycbcrEncoding
              << " quantization=" << format.quantization << " xfer=" << format.transferFunction
              << "\ncrop=" << crop.left << ',' << crop.top << ',' << crop.width << ',' << crop.height
              << std::endl;
    camera.start();
    // 存样前留出曝光稳定时间，帧数先达到上限时尝试保存最后一帧。
    const auto sampleReadyAt = Clock::now() + std::chrono::milliseconds(options.seconds == 1 ? 400 : 1000);
    const auto deadline = options.seconds ? Clock::now() + std::chrono::seconds(options.seconds)
                                          : Clock::time_point::max();
    uint32_t errors = 0, timeouts = 0;
    CaptureStats stats;
    bool saved = false;
    while (!stopRequested && (!options.frames || stats.count < options.frames)) {
        const auto now = Clock::now();
        if (now >= deadline)
            break;
        // 取帧最多等 1.5 秒，也受总运行时长约束。
        const auto waitUntil = std::min(deadline, now + std::chrono::milliseconds(1500));
        const auto waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(waitUntil - now).count();
        CameraFrame frame{};
        const auto status = camera.dequeue(frame, static_cast<int>(waitMs + 1));
        if (status == DequeueResult::Again)
            continue;
        if (status == DequeueResult::Timeout) {
            // 总时长到期是正常结束，提前无帧才计入超时。
            if (Clock::now() < deadline) {
                ++timeouts;
                break;
            }
            continue;
        }
        if (stats.count == 0) {
            std::cout << "first_frame index=" << frame.index << " sequence=" << frame.sequence
                      << " dma_fd=" << frame.dmaFd << " length=" << frame.length
                      << " bytesused=" << frame.bytesUsed << " y_offset=" << frame.offsets[0]
                      << " uv_offset=" << frame.offsets[1] << " timestamp_us=" << frame.timestampUs
                      << " flags=0x" << std::hex << frame.flags << std::dec << std::endl;
        }
        stats.observe(frame);
        if (frame.flags & V4L2_BUF_FLAG_ERROR) {
            ++errors;
        } else if (!saved && !options.sample.empty() &&
                   (Clock::now() >= sampleReadyAt || stats.count == options.frames)) {
            camera.saveFrame(frame, options.sample);
            saved = true;
            std::cout << "sample=" << options.sample << " sequence=" << frame.sequence << std::endl;
        }
        camera.requeue(frame.index);
    }
    camera.close();
    std::cout << "frames=" << stats.count << " sequence_gaps=" << stats.gaps << " error_frames=" << errors
              << " timeouts=" << timeouts << " fps=" << std::fixed << std::setprecision(2) << stats.fps()
              << " stopped=" << (stopRequested ? "signal" : "normal") << "\n";
    return (errors || timeouts || (!stats.count && !stopRequested) || (!options.sample.empty() && !saved)) ? 1 : 0;
}
} // 命名空间

int main(int argc, char** argv)
{
    std::signal(SIGINT, requestStop);
    std::signal(SIGTERM, requestStop);
    try {
        if (argc == 2 && std::string(argv[1]) == "--help") {
            usage();
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--ui")
            return runCameraUi(argc, argv, stopRequested);
        const auto options = parse(argc, argv);
        if (!options.previewMode)
            return runCapture(options);
        displayStream(options.preview, stopRequested);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
