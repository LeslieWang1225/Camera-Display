#pragma once

#include "inference/yolo_detector.hpp"
#include <algorithm>
#include <cairo/cairo.h>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <memory>
#include <stdexcept>

// 竖屏按面板原生方向绘制，横屏顺时针旋转状态条。
class PreviewOsd {
public:
    static constexpr uint32_t length = 704, thickness = 80;
    const uint32_t width, height;
    using Clock = std::chrono::steady_clock;

    PreviewOsd(const char* path, bool async, bool portrait, bool yolo, bool customBar = false)
        : width(yolo ? 1080 : (portrait ? length : thickness)),
          height(yolo ? 1920 : (portrait ? thickness : length)),
          path_(yolo ? "YOLOv8n" : path), async_(async), yolo_(yolo), customBar_(customBar) {}

    void prepare(uint8_t* pixels, uint32_t pitch)
    {
        // 开流前完成字体加载和首屏绘制。
        paint(pixels, pitch, {}, true);
    }

    bool update(uint8_t* pixels, uint32_t pitch, uint32_t captured, uint32_t displayed, uint32_t skipped,
                const Detections& results, bool force = false)
    {
        const auto now = Clock::now();
        const double seconds = std::chrono::duration<double>(now - last_).count();
        const bool stats = !lastCaptured_ || seconds >= 1.0;
        if (!force && !stats && (generation_ == results.generation || sameOverlay(drawnBoxes_, results.boxes)))
            return false;
        if (stats) {
            if (lastCaptured_ && !customBar_) {
                std::snprintf(capture_, sizeof(capture_), "%.1f", (captured - lastCaptured_) / seconds);
                std::snprintf(display_, sizeof(display_), "%.1f", (displayed - lastDisplayed_) / seconds);
                std::snprintf(drops_, sizeof(drops_), "%u", skipped);
            }
            last_ = now;
            lastCaptured_ = captured;
            lastDisplayed_ = displayed;
        }
        drawnBoxes_ = results.boxes;
        generation_ = results.generation;
        paint(pixels, pitch, results, stats);
        return true;
    }

private:
    static bool sameOverlay(const std::vector<Detection>& painted, const std::vector<Detection>& latest)
    {
        if (painted.size() != latest.size())
            return false;
        // 对比已上屏的框，小变化累积到阈值后仍会上屏。
        return std::equal(painted.begin(), painted.end(), latest.begin(), [](const Detection& a, const Detection& b) {
            return a.trackId == b.trackId && a.name == b.name &&
                   std::abs(a.left - b.left) < 4 && std::abs(a.top - b.top) < 4 &&
                   std::abs(a.right - b.right) < 4 && std::abs(a.bottom - b.bottom) < 4 &&
                   std::abs(a.score - b.score) < 0.04f;
        });
    }

    using Context = std::unique_ptr<cairo_t, decltype(&cairo_destroy)>;
    struct Rect { int x, y, right, bottom; };

    // 画布由 Cairo 持有，行跨度与 DRM 缓冲独立。
    static Context makeCanvas(int w, int h)
    {
        auto* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
        Context context(cairo_create(surface), cairo_destroy);
        cairo_surface_destroy(surface);
        return context;
    }

    static void text(cairo_t* cr, int x, int y, const char* value, bool label)
    {
        if (label)
            cairo_set_source_rgb(cr, 0.70, 0.80, 0.87);
        else
            cairo_set_source_rgb(cr, 1, 1, 1);
        cairo_select_font_face(cr, label ? "Noto Sans SC" : "DejaVu Sans",
                               CAIRO_FONT_SLANT_NORMAL, label ? CAIRO_FONT_WEIGHT_NORMAL : CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, label ? 18 : 28);
        cairo_move_to(cr, x, y);
        cairo_show_text(cr, value);
    }

    void drawBackground(cairo_t* cr)
    {
        cairo_set_source_rgba(cr, 0.035, 0.075, 0.12, 0.86);
        cairo_set_line_width(cr, 32);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_rectangle(cr, 16, 16, length - 32, thickness - 32);
        cairo_stroke_preserve(cr);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, 0.26, 0.93, 0.76);
        cairo_arc(cr, 28, 40, 7, 0, 6.284);
        cairo_fill(cr);

        text(cr, 50, 29, async_ ? "异步预览" : "同步预览", true);
        text(cr, 50, 63, path_, false);
        text(cr, 204, 29, "采集 FPS", true);
        text(cr, 370, 29, "显示 FPS", true);
        text(cr, 536, 29, "主动跳帧", true);
    }

    void orientBar(cairo_t* cr) const
    {
        if (width == thickness) {
            cairo_translate(cr, width, 0);
            cairo_rotate(cr, 1.5707963267948966);
        }
    }

    void updateBar()
    {
        if (!background_) {
            background_ = makeCanvas(yolo_ ? length : width, yolo_ ? thickness : height);
            bar_ = makeCanvas(yolo_ ? length : width, yolo_ ? thickness : height);
            orientBar(background_.get());
            drawBackground(background_.get());
        }
        auto* cr = bar_.get();
        cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
        cairo_set_source_surface(cr, cairo_get_target(background_.get()), 0, 0);
        cairo_paint(cr);
        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
        cairo_save(cr);
        orientBar(cr);
        text(cr, 204, 63, capture_, false);
        text(cr, 370, 63, display_, false);
        text(cr, 536, 63, drops_, false);
        cairo_restore(cr);
        if (cairo_status(background_.get()) || cairo_status(cr))
            throw std::runtime_error("Failed to render status bar");
    }

    void paint(uint8_t* pixels, uint32_t pitch, const Detections& results, bool stats)
    {
        if (!customBar_ && (stats || !bar_))
            updateBar();
        if (!yolo_) {
            copyOverlay(pixels, pitch, cairo_get_target(bar_.get()));
            return;
        }
        if (!canvas_)
            canvas_ = makeCanvas(width, height);
        auto* cr = canvas_.get();
        // 只清理上一轮画布画过的区域，避免全屏清空。
        cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
        for (const auto& r : regions_)
            cairo_rectangle(cr, r.x, r.y, r.right - r.x, r.bottom - r.y);
        if (!customBar_)
            cairo_rectangle(cr, 24, 24, length, thickness);
        cairo_fill(cr);
        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
        regions_.clear();
        drawBoxes(cr, results);
        if (!customBar_) {
            cairo_set_source_surface(cr, cairo_get_target(bar_.get()), 24, 24);
            cairo_rectangle(cr, 24, 24, length, thickness);
            cairo_fill(cr);
        }
        auto* surface = cairo_get_target(cr);
        if (cairo_status(cr) || cairo_surface_status(surface))
            throw std::runtime_error("Failed to render preview OSD");
        copyOverlay(pixels, pitch, surface);
    }

    void mark(int x, int y, int right, int bottom)
    {
        regions_.push_back({std::max(0, x), std::max(0, y),
                            std::min<int>(width, right), std::min<int>(height, bottom)});
    }

    void copyOverlay(uint8_t* pixels, uint32_t pitch, cairo_surface_t* surface)
    {
        cairo_surface_flush(surface);
        const auto* data = cairo_image_surface_get_data(surface);
        const auto stride = cairo_image_surface_get_stride(surface);
        const auto copy = [&](const Rect& r) {
            for (int y = r.y; y < r.bottom; ++y)
                std::memcpy(pixels + size_t(y) * pitch + r.x * 4,
                            data + size_t(y) * stride + r.x * 4, (r.right - r.x) * 4);
        };
        if (!yolo_) {
            copy({0, 0, int(width), int(height)});
            return;
        }
        auto [slot, first] = previous_.try_emplace(pixels);
        auto& history = slot->second;
        if (first) {
            copy({0, 0, int(width), int(height)});
        } else {
            // 每块 DRM 缓冲分别清除旧框，再同步本帧内容。
            for (const auto& r : history.regions)
                copy(r);
            for (const auto& r : regions_)
                copy(r);
            if (!customBar_ && history.statsFrame != lastCaptured_)
                copy({24, 24, 24 + length, 24 + thickness});
        }
        history.regions = regions_;
        history.statsFrame = lastCaptured_;
    }

    static int labelTop(const Detection& b)
    {
        return b.top >= 152 ? b.top - 42 : std::max(110, b.top + 4);
    }

    void drawBoxes(cairo_t* cr, const Detections& results)
    {
        cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 26);
        for (const auto& b : results.boxes) {
            mark(b.left - 5, b.top - 5, b.right + 5, b.top + 5);
            mark(b.left - 5, b.bottom - 5, b.right + 5, b.bottom + 5);
            mark(b.left - 5, b.top, b.left + 5, b.bottom);
            mark(b.right - 5, b.top, b.right + 5, b.bottom);
            cairo_rectangle(cr, b.left, b.top, b.right - b.left, b.bottom - b.top);
            cairo_set_source_rgba(cr, 0, 0, 0, 0.65);
            cairo_set_line_width(cr, 7);
            cairo_stroke_preserve(cr);
            cairo_set_source_rgb(cr, 0.12, 1, 0.69);
            cairo_set_line_width(cr, 4);
            cairo_stroke(cr);
            char label[96];
            std::snprintf(label, sizeof(label), "#%u %s %.0f%%", b.trackId, b.name.c_str(), 100 * b.score);
            cairo_text_extents_t extents{};
            cairo_text_extents(cr, label, &extents);
            const double w = extents.x_advance + 24;
            const double x = std::min<double>(b.left, 1080 - w);
            const int y = labelTop(b);
            mark(int(std::floor(x)) - 1, y - 1, int(std::ceil(x + w)) + 1, y + 43);
            cairo_rectangle(cr, x, y, w, 42);
            cairo_fill(cr);
            cairo_set_source_rgb(cr, 0.02, 0.09, 0.13);
            cairo_move_to(cr, x + 12, y + 30);
            cairo_show_text(cr, label);
        }
    }

    Context background_{nullptr, cairo_destroy}, bar_{nullptr, cairo_destroy}, canvas_{nullptr, cairo_destroy};
    struct BufferHistory {
        std::vector<Rect> regions;
        uint32_t statsFrame = 0;
    };
    std::unordered_map<uint8_t*, BufferHistory> previous_;
    std::vector<Rect> regions_;
    std::vector<Detection> drawnBoxes_;
    unsigned generation_ = 0;
    char capture_[24] = "--", display_[24] = "--", drops_[24] = "0";
    const char* path_;
    bool async_, yolo_, customBar_;
    Clock::time_point last_{};
    uint32_t lastCaptured_ = 0, lastDisplayed_ = 0;
};
