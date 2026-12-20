#pragma once

#include <linux/v4l2-subdev.h>
#include <optional>
#include <string>

// 从实际媒体拓扑解析节点路径，不依赖固定的 video 编号。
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
    // 新会话就绪后清除切换回退点，原始配置仍保留到退出。
    void confirm() { previous_.reset(); }
    void rollback();
    void restore();

private:
    // 同时保存传感器、ISP 与两路视频裁切，供完整回读和恢复。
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
