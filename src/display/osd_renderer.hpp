#pragma once

#include "inference/yolo_detector.hpp"

struct PreviewPanel;

// 绘制状态栏与检测框，只更新发生变化的图层区域。
class OsdRenderer {
public:
    OsdRenderer(const char* path, bool async, bool boxes,
                unsigned panelWidth, unsigned panelHeight, PreviewPanel* panel = nullptr);
    ~OsdRenderer();
    const unsigned width, height;

    // 绑定调用方持有的 ARGB 缓冲，首次调用时初始化绘制缓存。
    void prepare(int slot, uint8_t* pixels, uint32_t pitch, bool detecting);
    // 返回是否写入新内容，force 用于立即响应交互状态变化。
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
