#include "display/display_preview.hpp"
#include "display/drm_display.hpp"
#include "camera/aiq_manager.hpp"
#include "camera/media_controller.hpp"

#include "inference/yolo_detector.hpp"
#include <algorithm>
#include <QGuiApplication>
#include <QImage>
#include <QPainter>
#include <QSocketNotifier>
#include <QDir>
#include <chrono>
#include <cstdio>
#include <QHash>
#include <thread>
#include <memory>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace {
// 布局与触摸使用设计坐标，输出按 DSI 首选模式缩放。
constexpr int width = 1080, height = 1920, header = 112, footer = 184;
const QColor navy("#0c1825"), white("#f3f8ff"), mint("#54e2bf"), muted("#9eb3c9");
const QRect preview(28, 1766, 264, 124), detection(308, 1766, 264, 124),
            frameRate(588, 1766, 270, 124), exitKey(874, 1766, 178, 124);

void text(QPainter& p, QRect area, const QString& value, int size, QColor color, bool bold = false)
{
    // 各绘制线程独立缓存字体，避免重复构造。
    static thread_local QHash<int, QFont> fonts;
    const int key = size * 2 + bold;
    auto it = fonts.find(key);
    if (it == fonts.end()) {
        QFont font("Noto Sans SC");
        font.setPixelSize(size);
        font.setBold(bold);
        it = fonts.insert(key, font);
    }
    p.setFont(it.value());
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

// 缓存顶栏、底栏及数字字形，向 OSD 返回发生变化的区域。
class Panel final : public PreviewPanel {
    using Clock = std::chrono::steady_clock;
    QImage bars_{width, header + footer, QImage::Format_ARGB32_Premultiplied};
    Clock::time_point last_{};
    unsigned cap_ = 0, shown_ = 0, samples_ = 0;
    bool ai_ = false;
    int fps_;
    QSize screen_;
    QImage scaled_;
    QString values_[3];
    QImage buttons_[2];
    QHash<QChar, QImage> glyphs_;
    QImage loading_, disabled_;

public:
    Panel(int fps, QSize screen) : fps_(fps), screen_(screen) {}

    int headerHeight() const override { return qRound(header * double(screen_.height()) / height); }

    const QImage& paint(unsigned captured, unsigned displayed, unsigned samples,
                        bool ai, QRegion& dirty) override
    {
        const auto now = Clock::now();
        const double seconds = std::chrono::duration<double>(now - last_).count();
        // 首次显示或统计间隔不足时使用占位值。
        const bool valid = cap_ && seconds >= 0.95;
        const bool first = values_[0].isEmpty();
        auto rate = [&](unsigned n, unsigned prev) {
            return valid && n >= prev ? QString::number((n - prev) / seconds, 'f', 1) : QString("--");
        };
        QPainter p(&bars_);
        p.setRenderHint(QPainter::Antialiasing);
        if (first) {
            barsBackground(p, ai);
            dirty = bars_.rect();
        } else if (ai != ai_) {
            const QRect area = detection.translated(0, header + footer - height);
            p.drawImage(area.topLeft(), buttons_[ai]);
            dirty += area;
        }
        auto metric = [&](int index, int x, QString title, QString value) {
            if (values_[index] == value) return;
            values_[index] = value;
            const QRect area(x, 39, 220, 66);
            p.fillRect(area, navy);
            if (first) text(p, {x, 4, 220, 39}, title, 23, muted);
            drawValue(p, area, value);
            dirty += area;
        };
        metric(0, 365, "采集 FPS", rate(captured, cap_));
        metric(1, 596, "显示 FPS", rate(displayed, shown_));
        metric(2, 827, "推理 FPS", !ai ? "关闭" : (ai_ && samples ? rate(samples, samples_) : "加载中"));
        if (valid)
            std::printf("ui rates capture=%.2f display=%.2f inference=%.2f\n",
                        (captured-cap_)/seconds, (displayed-shown_)/seconds,
                        ai && ai_ && samples >= samples_ ? (samples-samples_)/seconds : 0.);
        last_ = now;
        cap_ = captured;
        shown_ = displayed;
        samples_ = samples;
        ai_ = ai;
        if (screen_ == QSize(width, height)) return bars_;
        if (!dirty.isEmpty()) {
            scaled_ = bars_.scaled(screen_.width(), qRound((header + footer) * double(screen_.height()) / height));
            dirty = scaled_.rect();
        }
        return scaled_;
    }

private:
    // 数字与状态字样在开流前栅格化，更新时仅拼接已有像素。
    void drawValue(QPainter& p, const QRect& area, const QString& value)
    {
        if (value == "关闭" || value == "加载中") {
            p.drawImage(area.topLeft(), value == "关闭" ? disabled_ : loading_);
            return;
        }
        int length = 0;
        for (auto c : value) {
            auto it = glyphs_.constFind(c);
            if (it == glyphs_.constEnd()) {
                text(p, area, value, 40, white, true);
                return;
            }
            length += it->width();
        }
        int x = area.x() + (area.width() - length) / 2;
        for (auto c : value) {
            const auto& glyph = glyphs_.constFind(c).value();
            p.drawImage(x, area.y(), glyph);
            x += glyph.width();
        }
    }

    void barsBackground(QPainter& p, bool ai)
    {
        p.fillRect(bars_.rect(), navy);
        lens(p, {64, 56}, 32);
        text(p, {112, 0, 230, header}, "视觉终端", 40, white, true);
        auto raster = [&](const QString& value, int w) {
            QImage image(w, 66, bars_.format());
            image.fill(navy);
            QPainter painter(&image);
            text(painter, image.rect(), value, 40, white, true);
            return image;
        };
        const QFontMetrics metrics(p.font());
        for (auto c : QStringLiteral("0123456789.-"))
            glyphs_.insert(c, raster(c, metrics.horizontalAdvance(c)));
        loading_ = raster("加载中", 220);
        disabled_ = raster("关闭", 220);
        p.save();
        p.translate(0, header + footer - height);
        buttons(p, true, ai, fps_);
        p.restore();
        for (int i = 0; i < 2; ++i) {
            buttons_[i] = QImage(detection.size(), bars_.format());
            QPainter button(&buttons_[i]);
            button.setRenderHint(QPainter::Antialiasing);
            button.translate(-detection.topLeft());
            buttons(button, true, i, fps_);
        }
    }
};

template<size_t Count>
struct Capabilities {
    unsigned char bits[(Count + 7) / 8]{};
    bool operator[](size_t bit) const { return bits[bit / 8] & (1u << (bit % 8)); }
};

// 将单点与多点 evdev 事件统一转换为界面按钮操作。
class Touch {
    int fd_ = -1, slot_ = 0;
    input_absinfo xRange_{}, yRange_{};
    bool multi_ = false, tracking_ = false, sent_ = false, nextContact_ = false;
    struct Contact { int x = -1, y = -1; bool down = false; };
    std::vector<Contact> contacts_;

    // 设备坐标归一化到界面设计尺寸，与按钮命中区域一致。
    static int scale(int v, const input_absinfo& range, int size)
    {
        return std::clamp(int(int64_t(v - range.minimum) * (size - 1) /
                              (range.maximum - range.minimum)), 0, size - 1);
    }

public:
    Touch()
    {
        for (const auto& name : QDir("/dev/input").entryList({"event*"}, QDir::System)) {
            const auto path = "/dev/input/" + name;
            int candidate = open(path.toLocal8Bit().constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (candidate < 0) continue;
            Capabilities<EV_CNT> events;
            Capabilities<ABS_CNT> axes;
            Capabilities<INPUT_PROP_CNT> props;
            Capabilities<KEY_CNT> keys;
            ioctl(candidate, EVIOCGPROP(sizeof(props)), &props);
            ioctl(candidate, EVIOCGBIT(EV_KEY, sizeof(keys)), &keys);
            ioctl(candidate, EVIOCGBIT(0, sizeof(events)), &events);
            ioctl(candidate, EVIOCGBIT(EV_ABS, sizeof(axes)), &axes);
            const bool mt = axes[ABS_MT_POSITION_X] && axes[ABS_MT_POSITION_Y];
            const bool tracking = mt && axes[ABS_MT_SLOT] && axes[ABS_MT_TRACKING_ID];
            input_absinfo x{}, y{}, slotRange{};
            if (!events[EV_ABS] || (!tracking && !keys[BTN_TOUCH]) ||
                ioctl(candidate, EVIOCGABS(mt ? ABS_MT_POSITION_X : ABS_X), &x) < 0 ||
                ioctl(candidate, EVIOCGABS(mt ? ABS_MT_POSITION_Y : ABS_Y), &y) < 0 ||
                x.maximum <= x.minimum || y.maximum <= y.minimum) {
                close(candidate);
                continue;
            }
            if (fd_ >= 0) close(fd_);
            fd_ = candidate;
            xRange_ = x;
            yRange_ = y;
            multi_ = mt;
            tracking_ = tracking;
            if (mt && axes[ABS_MT_SLOT]) ioctl(candidate, EVIOCGABS(ABS_MT_SLOT), &slotRange);
            contacts_.resize(std::clamp(slotRange.maximum, 0, 63) + 1);
            // 优先使用直接触摸屏，其余候选设备作为备选。
            if (props[INPUT_PROP_DIRECT]) break;
        }
        if (fd_ < 0) std::fprintf(stderr, "Touch unavailable. Use p/d/f/q with Enter.\n");
        else std::printf("ui touch slots=%zu tracking=%d\n", contacts_.size(), tracking_);
    }
    ~Touch() { if (fd_ >= 0) close(fd_); }
    int fd() const { return fd_; }

    char action()
    {
        input_event ev{};
        while (read(fd_, &ev, sizeof(ev)) == sizeof(ev)) {
            // 无 SLOT 的协议 A 用 BTN_TOUCH 释放，只处理首个触点。
            if (!tracking_ && ev.type == EV_SYN && ev.code == SYN_MT_REPORT) nextContact_ = true;
            if (ev.type == EV_ABS && ev.code == ABS_MT_SLOT) slot_ = ev.value;
            if (ev.type == EV_KEY && ev.code == BTN_TOUCH && !tracking_) {
                contacts_[0].down = ev.value != 0;
            }
            if (ev.type == EV_ABS && !nextContact_ && unsigned(slot_) < contacts_.size()) {
                auto& c = contacts_[slot_];
                if (tracking_ && ev.code == ABS_MT_TRACKING_ID) c.down = ev.value >= 0;
                if (ev.code == (multi_ ? ABS_MT_POSITION_X : ABS_X)) c.x = scale(ev.value, xRange_, width);
                if (ev.code == (multi_ ? ABS_MT_POSITION_Y : ABS_Y)) c.y = scale(ev.value, yRange_, height);
            }
            if (ev.type != EV_SYN || ev.code != SYN_REPORT) continue;
            nextContact_ = false;
            const auto it = std::find_if(contacts_.begin(), contacts_.end(), [](const Contact& c) { return c.down; });
            if (it == contacts_.end()) { sent_ = false; continue; }
            // 同一次按压只触发一次操作，全部松开后才重新允许触发。
            if (sent_ || it->x < 0 || it->y < 0) continue;
            sent_ = true;
            if (preview.contains(it->x, it->y)) return 'p';
            if (detection.contains(it->x, it->y)) return 'd';
            if (frameRate.contains(it->x, it->y)) return 'f';
            if (exitKey.contains(it->x, it->y)) return 'q';
        }
        return 0;
    }
};
}

int runCameraUi(int argc, char** argv, const StopEvent& quit)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    Touch touch;
    AiqManager::checkExclusive();
    MediaController mode;
    DsiOutput display(PreviewConfig{}.drmDevice);
    const QSize screen(display.width(), display.height());
    bool switching = false;
    StopEvent stop, done;
    YoloDetector detector;
    // 初始进入待机；startAi 保存下一轮预览需要恢复的检测状态。
    bool live = false, exiting = false, startAi = false;
    QString error;
    std::unique_ptr<Panel> panel;
    std::thread session;
    // 每轮会话在后台运行待机或预览，通过 done 通知界面线程。
    auto start = [&] {
        // 上轮线程已结束，复位停止和完成事件后再创建新会话。
        stop.reset();
        done.reset();
        panel = std::make_unique<Panel>(mode.fps(), screen);
        panel->detect = live && startAi;
        if (live) detector.enable(startAi);
        std::printf("ui live=%d\n", live);
        session = std::thread([&] {
            try {
                if (live) {
                    // 预览会话准备检测能力，实际是否推理由 startAi 控制。
                    PreviewConfig config;
                    config.async = config.osd = config.yolo = true;
                    config.panel = panel.get();
                    config.detector = &detector;
                    config.sensorFps = mode.fps();
                    config.device = mode.nodes().mainPath;
                    config.selfPath = mode.nodes().selfPath;
                    AiqManager aiq(mode);
                    displayStream(config, display, aiq, stop);
                } else {
                    // 待机仅展示静态界面，不启动相机采集和 3A。
                    const auto image = standby(error, mode.fps()).scaled(screen);
                    displayStandby(display, image.constBits(), image.bytesPerLine(), stop);
                }
            } catch (const std::exception& e) {
                if (!stop || !live)
                    error = QString::fromUtf8(e.what());
                std::fprintf(stderr, "UI session: %s\n", e.what());
                if (live && !stop) {
                    // 非主动停止的预览故障尝试回退尚未确认的帧率切换。
                    try {
                        AiqManager::checkExclusive();
                        mode.rollback();
                    } catch (const std::exception& rollback) {
                        std::fprintf(stderr, "Camera rollback: %s\n", rollback.what());
                    }
                }
            }
            done.request();
        });
    };
    // 预览和帧率切换先停止当前会话，检测开关可在预览中直接更新。
    auto action = [&](char key) {
        if (quit || key == 'q') {
            // 先标记退出并唤醒当前会话，等待资源释放后结束事件循环。
            exiting = true;
            stop.request();
            if (std::getenv("COURSE_PROFILE")) std::fprintf(stderr, "profile stop_received ui\n");
        } else if (!stop && !done) {
            // 会话正在停止或已经结束时忽略切换，避免重复发起操作。
            if (key == 'f') {
                // 保存检测开关，停流后切换帧率，下一轮保持当前待机或预览模式。
                startAi = panel->detect;
                switching = true;
                stop.request();
            } else if (key == 'p' || (key == 'd' && !live)) {
                // p 切换待机与预览；待机按 d 则直接进入带检测的预览。
                startAi = key == 'd';
                stop.request();
            } else if (key == 'd') {
                // 预览中只切换副路检测，主路视频会话继续运行。
                const auto begin = std::chrono::steady_clock::now();
                const bool enabled = !panel->detect;
                detector.enable(enabled);
                {
                    std::lock_guard<std::mutex> lock(panel->control);
                    panel->toggleUs = std::chrono::duration_cast<std::chrono::microseconds>(
                        begin.time_since_epoch()).count();
                    panel->detect = enabled;
                    // 立即请求刷新按钮和检测框，无需等待周期统计更新。
                    if (panel->redraw) panel->redraw();
                }
                std::printf("ui detector=%s request_ms=%.3f\n", enabled ? "on" : "off",
                            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count());
            }
        }
    };
    // 将键盘、触摸、进程信号和会话结束事件接入 Qt 事件循环。
    QSocketNotifier input(STDIN_FILENO, QSocketNotifier::Read);
    QObject::connect(&input, &QSocketNotifier::activated, [&] {
        char key;
        const auto n = read(STDIN_FILENO, &key, 1);
        if (n == 1) action(key);
        else if (!n || errno != EINTR) input.setEnabled(false);
    });
    std::unique_ptr<QSocketNotifier> finger;
    if (touch.fd() >= 0) {
        finger = std::make_unique<QSocketNotifier>(touch.fd(), QSocketNotifier::Read);
        QObject::connect(finger.get(), &QSocketNotifier::activated, [&] { action(touch.action()); });
    }
    QSocketNotifier signal(quit.fd(), QSocketNotifier::Read);
    QObject::connect(&signal, &QSocketNotifier::activated, [&] {
        signal.setEnabled(false);
        action('q');
    });
    QSocketNotifier finished(done.fd(), QSocketNotifier::Read);
    QObject::connect(&finished, &QSocketNotifier::activated, [&] {
        // 等待相机和 AIQ 释放后，才切换模式或启动下一轮。
        session.join();
        if (exiting || quit || (!live && !stop)) {
            // 主动退出返回成功；待机会话非主动结束时按异常退出。
            app.exit(exiting || quit ? 0 : 1);
            return;
        }
        if (switching) {
            // 帧率切换在旧会话释放后执行，不翻转 live 状态。
            switching = false;
            error.clear();
            try {
                AiqManager::checkExclusive();
                mode.toggle();
            } catch (const std::exception& e) {
                error = QString::fromUtf8(e.what());
                std::fprintf(stderr, "FPS switch: %s\n", e.what());
                // 切换失败回到待机，展示错误并允许用户重新启动。
                live = false;
            }
        } else {
            // 普通停止或预览故障后转入另一模式，启动预览时清除旧错误。
            live = !live;
            if (live) error.clear();
        }
        start();
    });
    start();
    const int result = app.exec();
    stop.request();
    if (session.joinable())
        session.join();
    display.restore();
    mode.restore();
    return result;
}
