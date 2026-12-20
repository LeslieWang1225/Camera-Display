#pragma once

#include "drm_display.hpp"

class V4L2Capture;
class PreviewWorker;
struct CameraFrame;
struct PreviewConfig;

class FrameProcessor {
public:
    virtual ~FrameProcessor() = default;
    virtual DisplayBuffer process(const CameraFrame& frame, PreviewWorker& worker) = 0;
    static std::unique_ptr<FrameProcessor> create(const PreviewConfig& config,
                                                  V4L2Capture& camera, DsiOutput& display);
};
