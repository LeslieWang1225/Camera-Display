#pragma once

#include <QProcess>
#include <QRegularExpression>
#include <QThread>
#include <stdexcept>
#include <cstdio>

// 只在预览会话完全退出后调用。实体编号来自本次媒体拓扑。
class CameraMode {
    enum Mode { Full30, Bin30, Bin60 };
    QString sensor_, isp_, node_;
    QStringList crops_;
    Mode original_, current_;
    bool changed_ = false;
    const QString service_ = "/etc/init.d/S40rkaiq_3A";

    static QString run(const QString& program, const QStringList& args)
    {
        QProcess process;
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.start(program, args);
        if (!process.waitForFinished(4000) || process.exitStatus() != QProcess::NormalExit || process.exitCode())
            throw std::runtime_error((program + " " + args.join(" ") + " " + process.readAll()).toStdString());
        return QString::fromUtf8(process.readAll());
    }

    Mode readMode()
    {
        const auto graph = run("media-ctl", {"-p"});
        auto entity = [&](const QString& name) {
            const auto match = QRegularExpression("entity ([0-9]+): " + name +
                "[^\\n]*\\n[^\\n]*\\n\\s*device node name (\\S+)").match(graph);
            if (!match.hasMatch()) throw std::runtime_error("IMX415 / RKISP topology unavailable");
            return match;
        };
        const auto sensor = entity("[^\\n]*imx415");
        sensor_ = sensor.captured(1);
        node_ = sensor.captured(2);
        isp_ = entity("rkisp-isp-subdev").captured(1);
        const auto format = graph.mid(sensor.capturedEnd()).section("- entity", 0, 0);
        if (format.contains("SGBRG10_1X10/3864x2192@10000/300000")) return Full30;
        if (format.contains("SGBRG12_1X12/1944x1097@10000/300000")) return Bin30;
        if (format.contains("SGBRG12_1X12/1944x1097@10000/600000")) return Bin60;
        throw std::runtime_error("Unsupported IMX415 format");
    }

    static QString crop(const QString& device)
    {
        const auto info = run("v4l2-ctl", {"-d", device, "--get-selection=target=crop"});
        const auto values = QRegularExpression("Left ([-0-9]+), Top ([-0-9]+), Width ([0-9]+), Height ([0-9]+)").match(info);
        if (!values.hasMatch()) throw std::runtime_error("Cannot read video crop");
        return QString("left=%1,top=%2,width=%3,height=%4").arg(values.captured(1), values.captured(2),
                                                               values.captured(3), values.captured(4));
    }

    static bool aiqRunning()
    {
        QProcess pid;
        pid.start("pidof", {"-s", "rkaiq_3A_server"});
        return pid.waitForFinished(1000) && pid.exitCode() == 0;
    }

    void aiq(bool start)
    {
        if (aiqRunning() == start) return;
        run(service_, {start ? "start" : "stop"});
        for (int i = 0; i < 40; ++i) {
            QThread::msleep(50);
            if (aiqRunning() == start) return;
        }
        throw std::runtime_error("3A service timeout");
    }

    void apply(Mode mode)
    {
        aiq(false);
        const bool full = mode == Full30;
        const QString raw = full ? "SGBRG10_1X10/3864x2192" : "SGBRG12_1X12/1944x1097";
        const QString size = full ? "3840x2160" : "1920x1080";
        run("media-ctl", {"-V", sensor_ + ":0[fmt:" + raw + "]"});
        run("media-ctl", {"-V", isp_ + ":0[fmt:" + raw + " crop:" +
                          (full ? "(12,16)/" : "(12,8)/") + size + "]"});
        run("media-ctl", {"-V", isp_ + ":2[fmt:YUYV8_2X8/" + size + " crop:(0,0)/" + size + "]"});
        // 两路裁切都随 ISP 切换，回到原模式时还原启动值。
        for (int i = 0; i < 2; ++i) {
            const QString device = QString("/dev/video%1").arg(i);
            const auto rect = mode == original_ ? crops_.at(i) : QString("left=0,top=0,width=1920,height=1080");
            run("v4l2-ctl", {"-d", device, "--set-selection=target=crop," + rect});
            if (crop(device) != rect) throw std::runtime_error("Crop mismatch");
        }
        if (!full)
            run("v4l2-ctl", {"-d", node_, "--set-subdev-fps", mode == Bin60 ? "pad=0,fps=60" : "pad=0,fps=30"});
        if (readMode() != mode) throw std::runtime_error("Sensor mode mismatch");
        aiq(true);
        current_ = mode;
        changed_ = current_ != original_;
        std::printf("ui mode=%s\n", full ? "4K30" : mode == Bin60 ? "1080p60" : "1080p30");
    }

public:
    CameraMode() : original_(readMode()), current_(original_) {}
    int fps() const { return current_ == Bin60 ? 60 : 30; }

    void restartAiq()
    {
        aiq(false);
        aiq(true);
    }

    void toggle()
    {
        if (!aiqRunning()) throw std::runtime_error("Start RKAIQ before changing FPS");
        if (crops_.isEmpty())
            crops_ = QStringList{crop("/dev/video0"), crop("/dev/video1")};
        const auto previous = current_;
        changed_ = true;
        try {
            apply(current_ == Bin60 ? Bin30 : Bin60);
        } catch (...) {
            try { apply(previous); } catch (...) { aiq(true); }
            throw;
        }
    }

    void restore()
    {
        if (changed_) {
            try { apply(original_); } catch (...) { aiq(true); throw; }
        }
    }
};
