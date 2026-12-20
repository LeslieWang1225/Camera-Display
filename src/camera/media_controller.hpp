#pragma once

#include <linux/v4l2-subdev.h>
#include <optional>
#include <string>

struct CameraNodes {
    std::string driver, sensorName, sensor, isp, mainPath, selfPath;
};

// 只在视频流和 AIQ 均停止时切换或恢复模式。
class MediaController {
public:
    explicit MediaController(const std::string& device = {});
    ~MediaController();
    MediaController(const MediaController&) = delete;
    MediaController& operator=(const MediaController&) = delete;

    const CameraNodes& nodes() const { return nodes_; }
    unsigned fps() const { return fps_; }
    const v4l2_rect& outputCrop() const { return outputCrop_; }
    bool usesMainPath(const std::string& path) const;
    void toggle();
    void confirm() { previous_.reset(); }
    void rollback();
    void restore();

private:
    struct State {
        v4l2_subdev_format sensor{}, sink{}, source{};
        v4l2_subdev_frame_interval interval{};
        v4l2_subdev_selection inputCrop{}, outputCrop{};
        v4l2_selection mainCrop{}, selfCrop{};
        unsigned fps() const;
        bool matches(const State& other) const;
    };
    State read() const;
    void apply(State state);

    CameraNodes nodes_;
    State original_;
    std::optional<State> previous_;
    v4l2_rect outputCrop_{};
    unsigned fps_ = 0;
    int mediaFd_ = -1;
};
