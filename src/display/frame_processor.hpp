#pragma once

#include "drm_display.hpp"

class V4L2Capture;
class PreviewWorker;
struct CameraFrame;
struct PreviewConfig;

// 把采集帧转换为可显示缓冲，并在读完源像素后归还采集槽。
class FrameProcessor {
public:
    virtual ~FrameProcessor() = default;
    virtual DisplayBuffer process(const CameraFrame& frame, PreviewWorker& worker) = 0;
    static std::unique_ptr<FrameProcessor> create(const PreviewConfig& config,
                                                  V4L2Capture& camera, DsiOutput& display);
};
