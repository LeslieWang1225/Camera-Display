#pragma once

#include "inference/yolo_detector.hpp"

struct PreviewPanel;

class OsdRenderer {
public:
    OsdRenderer(const char* path, bool async, bool boxes,
                unsigned panelWidth, unsigned panelHeight, PreviewPanel* panel = nullptr);
    ~OsdRenderer();
    const unsigned width, height;

    void prepare(int slot, uint8_t* pixels, uint32_t pitch, bool detecting);
    bool update(int slot, unsigned captured, unsigned displayed, unsigned skipped,
                const Detections& results, bool detecting, bool force);
    void printProfile() const;

private:
    struct State;
    std::unique_ptr<State> state_;
    const char* path_;
    bool async_, boxes_;
    PreviewPanel* panel_;
};
