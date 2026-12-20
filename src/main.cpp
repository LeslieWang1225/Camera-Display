#include "display/display_preview.hpp"
#include "display/drm_display.hpp"
#include <QGuiApplication>
#include "camera/aiq_manager.hpp"
#include "inference/yolo_detector.hpp"
#include "camera/media_controller.hpp"
#include "capture/capture_stats.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <system_error>
#include <cstdio>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>

namespace {
// 信号处理只请求停止，资源回收由主流程完成。
std::atomic<StopEvent*> signalTarget{nullptr};
static_assert(decltype(signalTarget)::is_always_lock_free);
void requestStop(int)
{
    if (auto* event = signalTarget.load()) event->request();
}

void usage()
{
    std::cout << "Interactive preview: camera_app --ui\n";
    std::cout << "Usage: camera_app [--mode capture] [--device PATH] [--width N] [--height N]\n"
                 "                  [--frames N] [--duration SECONDS] [--save-frame PATH]\n"
                 "                  [--crop LEFT,TOP,WIDTH,HEIGHT]\n"
                 "       camera_app --mode preview [--path rga|cpu] [--async] [--osd] [--yolo] [--device PATH]\n"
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
    if (value == "rga") return PreviewPath::Rga;
    if (value == "cpu") return PreviewPath::Cpu;
    throw std::invalid_argument("Unknown preview path: " + value);
}

// 汇总命令行参数，分别传给采集和预览入口。
struct Options {
    CaptureConfig config;
    uint32_t frames = 0;
    uint32_t seconds = 0;
    std::string sample;
    PreviewConfig preview;
    bool previewMode = false;
};

// 解析参数并检查模式间的选项约束。
Options parse(int argc, char** argv)
{
    Options options;
    bool captureSizeSet = false, previewOptionsSet = false;
    for (int index = 1; index < argc; ++index) {
        const std::string key = argv[index];
        if (key == "--yolo") {
            // 检测依赖异步预览和结果图层，开启时同步启用三项能力。
            previewOptionsSet = true;
            options.preview.yolo = options.preview.osd = options.preview.async = true;
            continue;
        }
        if (key == "--async" || key == "--osd") {
            // 无值开关处理后直接读取下一项，不消耗后续参数。
            previewOptionsSet = true;
            if (key == "--async")
                options.preview.async = true;
            else
                options.preview.osd = true;
            continue;
        }
        // 其余选项必须成对提供名称和值，缺值时终止解析。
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
            // 未指定模式时保持采集模式，preview 才进入屏幕预览。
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
        // 预览尺寸来自面板，禁止混用采集模式的尺寸、帧数和存样参数。
        if (options.frames || !options.sample.empty() || captureSizeSet)
            throw std::invalid_argument("Preview uses the native DSI size; use --duration and --crop");
        // 当前检测流程只支持 RGA 预览路径。
        if (options.preview.yolo && options.preview.path != PreviewPath::Rga)
            throw std::invalid_argument("--yolo requires --path rga");
        if (options.seconds) options.preview.seconds = static_cast<int>(options.seconds);
        // RGA 预览要求全幅输入，显式裁切仅交给 CPU 路径处理。
        if (options.config.useCrop && options.preview.path == PreviewPath::Rga)
            throw std::invalid_argument("--path rga uses the full sensor view; omit --crop");
        if (options.config.useCrop)
            options.preview.crop = options.config.crop;
    } else if (previewOptionsSet) {
        // 即使选项出现在 --mode 之前，也在解析结束后统一拒绝模式冲突。
        throw std::invalid_argument("--path, --drm-device, --async, --osd and --yolo require preview mode");
    }
    // 未给帧数和时长时默认采集十秒；同时给出时由先到的上限结束。
    if (!options.frames && !options.seconds)
        options.seconds = 10;
    // NV12 色度按 2×2 亮度块采样，宽高都必须为偶数。
    if ((options.config.width | options.config.height) % 2)
        throw std::invalid_argument("NV12 requires even width and height");
    return options;
}

// 按帧数或时长采集，可选保存一帧 NV12 样本。
int runCapture(const Options& options, AiqManager& aiq, const StopEvent& stopRequested)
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
    aiq.streamStarted();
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
        // 无帧故障和运行时长独立于停止事件。
        const auto waitUntil = std::min(deadline, now + std::chrono::seconds(2));
        const auto waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(waitUntil - now).count();
        CameraFrame frame{};
        const auto status = camera.dequeue(frame, static_cast<int>(waitMs + 1), stopRequested.fd());
        // 停止立即退出，暂时无帧则继续等待，不计为采集故障。
        if (status == DequeueResult::Stopped) break;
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
        if (!(frame.flags & V4L2_BUF_FLAG_ERROR)) aiq.observeFrame();
        stats.observe(frame);
        // 错误帧只计数；有效帧满足预热或帧数上限条件后才存样。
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
    if (stopRequested && std::getenv("COURSE_PROFILE")) std::fprintf(stderr, "profile stop_received capture\n");
    camera.close();
    std::cout << "frames=" << stats.count << " sequence_gaps=" << stats.gaps << " error_frames=" << errors
              << " timeouts=" << timeouts << " fps=" << std::fixed << std::setprecision(2) << stats.fps()
              << " stopped=" << (stopRequested ? "signal" : "normal") << "\n";
    return (errors || timeouts || (!stats.count && !stopRequested) || (!options.sample.empty() && !saved)) ? 1 : 0;
}
} // 命名空间

int main(int argc, char** argv)
{
    try {
        static StopEvent stopRequested;
        signalTarget = &stopRequested;
        struct sigaction action{};
        action.sa_handler = requestStop;
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGINT, &action, nullptr) || sigaction(SIGTERM, &action, nullptr))
            throw std::system_error(errno, std::generic_category(), "sigaction");
        // 帮助与交互界面是独立入口，不进入普通命令行模式解析。
        if (argc == 2 && std::string(argv[1]) == "--help") {
            usage();
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--ui")
            return runCameraUi(argc, argv, stopRequested);
        auto options = parse(argc, argv);
        std::optional<QGuiApplication> gui;
        if (options.preview.osd) {
            // 只有需要绘制图层时才初始化 Qt，使用离屏平台生成像素。
            qputenv("QT_QPA_PLATFORM", "offscreen");
            gui.emplace(argc, argv);
        }
        // 先确认相机独占，再建立媒体、3A 和显示会话。
        AiqManager::checkExclusive();
        MediaController media(options.config.device);
        // 未指定设备时选用实际拓扑中的主路；检测也要求预览使用主路。
        if (options.config.device.empty()) options.config.device = media.nodes().mainPath;
        if (options.preview.yolo && !media.usesMainPath(options.config.device))
            throw std::invalid_argument("--yolo requires the RKISP MainPath");
        int result = 0;
        {
            AiqManager aiq(media);
            if (options.previewMode) {
                // 预览分支按需创建检测器，再启动显示与采集流水线。
                std::optional<YoloDetector> detector;
                if (options.preview.yolo) {
                    options.preview.detector = &detector.emplace();
                    detector->enable(true);
                }
                options.preview.device = options.config.device;
                options.preview.selfPath = media.nodes().selfPath;
                DsiOutput display(options.preview.drmDevice);
                displayStream(options.preview, display, aiq, stopRequested);
            } else {
                // 采集分支只统计或存样，不创建显示输出。
                result = runCapture(options, aiq, stopRequested);
            }
        }
        // AIQ 与视频流退出作用域后再恢复媒体配置。
        media.restore();
        return result;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
