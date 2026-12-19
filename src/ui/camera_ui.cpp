#include "display/display_preview.hpp"
#include "camera_mode.hpp"

#include <QGuiApplication>
#include <QImage>
#include <QPainter>
#include <QTimer>
#include <QDir>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <memory>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace {
constexpr int width = 1080, height = 1920, header = 112, footer = 184;
const QColor navy("#0c1825"), white("#f3f8ff"), mint("#54e2bf"), muted("#9eb3c9");
const QRect preview(28, 1766, 264, 124), detection(308, 1766, 264, 124),
            frameRate(588, 1766, 270, 124), exitKey(874, 1766, 178, 124);

void text(QPainter& p, QRect area, const QString& value, int size, QColor color, bool bold = false)
{
    QFont font("Noto Sans SC");
    font.setPixelSize(size);
    font.setBold(bold);
    p.setFont(font);
    p.setPen(color);
    p.drawText(area, Qt::AlignCenter, value);
}

void lens(QPainter& p, QPoint center, int radius)
{
    p.save();
    p.translate(center);
    p.setPen(QPen(mint, radius * 0.09, Qt::SolidLine, Qt::RoundCap));
    p.drawEllipse(QPoint(), radius, radius);
    for (int i = 0; i < 6; ++i) {
        p.drawLine(QPointF(-radius * .35, -radius * .91), QPointF(radius * .47, -radius * .16));
        p.rotate(60);
    }
    p.restore();
}

void buttons(QPainter& p, bool live, bool ai, int fps)
{
    p.fillRect(0, height - footer, width, footer, navy);
    auto button = [&](QRect r, QString name, QColor bg, QColor fg) {
        p.setPen(Qt::NoPen);
        p.setBrush(bg);
        p.drawRoundedRect(r, 28, 28);
        text(p, r, name, 36, fg, true);
    };
    button(preview, live ? "停止预览" : "启动预览", live ? QColor("#23374b") : mint, live ? white : navy);
    button(detection, ai ? "关闭检测" : "开启检测", ai ? QColor("#19483f") : (live ? mint : QColor("#23374b")),
           ai ? mint : (live ? navy : white));
    button(frameRate, fps == 60 ? "切到 30 帧" : "切到 60 帧", QColor("#23374b"), white);
    button(exitKey, "退出", QColor("#352532"), QColor("#ffb4b8"));
}

QImage standby(const QString& error, int fps)
{
    QImage image(width, height, QImage::Format_ARGB32_Premultiplied);
    image.fill(navy);
    QPainter p(&image);
    p.setRenderHint(QPainter::Antialiasing);
    text(p, {0, 110, width, 60}, "RK3568     /     IMX415", 32, muted, true);
    p.setBrush(Qt::NoBrush);
    for (int r : {196, 284, 372}) {
        p.setPen(QPen(QColor("#193343"), 2));
        p.drawEllipse(QPoint(540, 713), r, r);
    }
    lens(p, {540, 713}, 118);
    text(p, {0, 1140, width, 112}, "智能视觉终端", 72, white, true);
    text(p, {0, 1270, width, 76}, error.isEmpty() ? QString("相机待机   /   %1 FPS").arg(fps) : "启动异常，请检查设备后重试",
         38, error.isEmpty() ? mint : QColor("#ffb4b8"));
    if (!error.isEmpty())
        text(p, {36, 1370, 1008, 160}, error.left(68), 24, muted);
    buttons(p, false, false, fps);
    return image;
}

class Panel final : public PreviewPanel {
    using Clock = std::chrono::steady_clock;
    QImage bars_{width, header + footer, QImage::Format_ARGB32_Premultiplied};
    Clock::time_point last_{};
    unsigned cap_ = 0, shown_ = 0, samples_ = 0;
    bool ai_ = false;
    int fps_;

public:
    explicit Panel(int fps) : fps_(fps) {}

    void paint(uint8_t* pixels, uint32_t pitch, unsigned captured, unsigned displayed,
               unsigned samples, bool ai) override
    {
        auto now = Clock::now();
        double seconds = std::chrono::duration<double>(now - last_).count();
        if (seconds >= 0.95 || ai != ai_ || (!cap_ && captured)) {
            const bool valid = cap_ && seconds >= 0.95;
            auto rate = [&](unsigned n, unsigned prev) {
                return valid ? QString::number((n - prev) / seconds, 'f', 1) : QString("--");
            };
            bars_.fill(navy);
            QPainter p(&bars_);
            p.setRenderHint(QPainter::Antialiasing);
            lens(p, {64, 56}, 32);
            text(p, {112, 0, 230, header}, "视觉终端", 40, white, true);
            auto metric = [&](int x, QString title, QString value) {
                text(p, {x, 4, 220, 39}, title, 23, muted);
                text(p, {x, 39, 220, 66}, value, 40, white, true);
            };
            metric(365, "采集 FPS", rate(captured, cap_));
            metric(596, "显示 FPS", rate(displayed, shown_));
            metric(827, "推理 FPS", !ai ? "关闭" : (ai_ && samples ? rate(samples, samples_) : "加载中"));
            p.translate(0, header + footer - height);
            buttons(p, true, ai, fps_);
            if (valid)
                std::printf("ui rates capture=%.2f display=%.2f inference=%.2f\n",
                            (captured-cap_)/seconds, (displayed-shown_)/seconds,
                            ai && ai_ ? (samples-samples_)/seconds : 0.);
            last_ = now;
            cap_ = captured;
            shown_ = displayed;
            samples_ = samples;
            ai_ = ai;
        }
        // 只同步上下控制区，保留中间检测框和独立视频层。
        for (int y = 0; y < bars_.height(); ++y) {
            const int row = y < header ? y : y + height - bars_.height();
            std::memcpy(pixels + row * pitch, bars_.constScanLine(y), width * 4);
        }
    }
};

class Touch {
    int fd_ = -1;
    input_absinfo xRange_{}, yRange_{};
    int x_ = -1, y_ = -1;
    bool down_ = false, sent_ = false;
public:
    Touch()
    {
        for (const auto& name : QDir("/dev/input").entryList({"event*"}, QDir::System)) {
            const auto path = "/dev/input/" + name;
            int fd = open(path.toLocal8Bit().constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) continue;
            char id[128]{};
            if (ioctl(fd, EVIOCGNAME(sizeof(id)), id) > 0 && std::strstr(id, "dsi1_ts_gt9") &&
                ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &xRange_) == 0 &&
                ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &yRange_) == 0 &&
                xRange_.maximum > xRange_.minimum && yRange_.maximum > yRange_.minimum) {
                fd_ = fd;
                std::printf("ui touch=%s\n", id);
                return;
            }
            close(fd);
        }
        std::fprintf(stderr, "Touch unavailable. Use p/d/f/q with Enter.\n");
    }
    ~Touch() { if (fd_ >= 0) close(fd_); }

    char action()
    {
        input_event ev{};
        while (fd_ >= 0 && read(fd_, &ev, sizeof(ev)) == sizeof(ev)) {
            if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                down_ = ev.value;
                if (!down_) { sent_ = false; x_ = y_ = -1; }
            }
            if (ev.type == EV_ABS && ev.code == ABS_MT_POSITION_X)
                x_ = (ev.value - xRange_.minimum) * width / (xRange_.maximum - xRange_.minimum);
            if (ev.type == EV_ABS && ev.code == ABS_MT_POSITION_Y)
                y_ = (ev.value - yRange_.minimum) * height / (yRange_.maximum - yRange_.minimum);
            if (ev.type == EV_SYN && ev.code == SYN_REPORT && down_ && !sent_ && x_ >= 0 && y_ >= 0) {
                sent_ = true;
                if (preview.contains(x_, y_)) return 'p';
                if (detection.contains(x_, y_)) return 'd';
                if (frameRate.contains(x_, y_)) return 'f';
                if (exitKey.contains(x_, y_)) return 'q';
            }
        }
        pollfd input{STDIN_FILENO, POLLIN, 0};
        char key;
        if (poll(&input, 1, 0) > 0 && (input.revents & POLLIN) && read(0, &key, 1) == 1)
            return key;
        return 0;
    }
};
}

int runCameraUi(int argc, char** argv, const std::atomic<bool>& quit)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    Touch touch;
    CameraMode mode;
    bool switching = false;
    std::atomic<bool> stop{false}, done{false};
    bool live = false, exiting = false, startAi = false;
    QString error;
    std::unique_ptr<Panel> panel;
    std::thread session;
    auto start = [&] {
        stop = done = false;
        panel = std::make_unique<Panel>(mode.fps());
        panel->detect = live && startAi;
        std::printf("ui live=%d\n", live);
        session = std::thread([&] {
            try {
                if (live) {
                    PreviewConfig config;
                    config.async = config.osd = config.yolo = true;
                    config.panel = panel.get();
                    config.sensorFps = mode.fps();
                    try {
                        displayStream(config, stop);
                    } catch (const AiqStartupError& e) {
                        // 会话已退流，只针对参数未生效重试一次。
                        if (!stop) {
                            std::fprintf(stderr, "%s, restarting 3A once\n", e.what());
                            mode.restartAiq();
                            if (!stop) displayStream(config, stop);
                        }
                    }
                } else {
                    const auto image = standby(error, mode.fps());
                    displayStandby(image.constBits(), stop);
                }
            } catch (const std::exception& e) {
                if (!stop || !live)
                    error = QString::fromUtf8(e.what());
                std::fprintf(stderr, "UI session: %s\n", e.what());
            }
            done = true;
        });
    };
    QTimer timer;
    QObject::connect(&timer, &QTimer::timeout, [&] {
        const auto key = touch.action();
        if (quit || key == 'q') {
            exiting = true;
            stop = true;
        } else if (!stop && !done) {
            if (key == 'f') {
                startAi = panel->detect;
                switching = true;
                stop = true;
            } else if (key == 'p' || (key == 'd' && !live)) {
                startAi = key == 'd';
                stop = true;
            } else if (key == 'd') {
                panel->detect = !panel->detect;
            }
        }
        if (!done) return;
        session.join();
        if (exiting || (!live && !stop)) {
            app.exit(exiting ? 0 : 1);
            return;
        }
        if (switching) {
            switching = false;
            error.clear();
            try {
                mode.toggle();
            } catch (const std::exception& e) {
                error = QString::fromUtf8(e.what());
                std::fprintf(stderr, "FPS switch: %s\n", e.what());
                live = false;
            }
        } else {
            live = !live;
            if (live) error.clear();
        }
        start();
    });
    start();
    timer.start(16);
    const int result = app.exec();
    stop = true;
    if (session.joinable())
        session.join();
    mode.restore();
    return result;
}
