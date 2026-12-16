#pragma once

#include "yolo_detector.hpp"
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

    PreviewOsd(const char* path, bool async, bool portrait, bool yolo)
        : width(yolo ? 1080 : (portrait ? length : thickness)),
          height(yolo ? 1920 : (portrait ? thickness : length)),
          path_(yolo ? "YOLOv8n" : path), async_(async), yolo_(yolo) {}

    void prepare(uint8_t* pixels, uint32_t pitch)
    {
        // 开流前完成字体加载和首屏绘制。
        paint(pixels, pitch, {});
    }

    bool update(uint8_t* pixels, uint32_t pitch, uint32_t captured, uint32_t displayed, uint32_t skipped,
                const Detections& results)
    {
        const auto now = Clock::now();
        const double seconds = std::chrono::duration<double>(now - last_).count();
        const bool stats = !lastCaptured_ || seconds >= 1.0;
        if (!stats && (generation_ == results.generation || sameOverlay(drawnBoxes_, results.boxes)))
            return false;
        if (stats) {
            if (lastCaptured_) {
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
        paint(pixels, pitch, results);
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

    void paint(uint8_t* pixels, uint32_t pitch, const Detections& results)
    {
        // 在可缓存内存混合透明像素，避免反复读取 DRM 映射。
        if (yolo_)
            canvas_.resize(size_t(pitch) * height);
        std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> surface(
            cairo_image_surface_create_for_data(yolo_ ? canvas_.data() : pixels, CAIRO_FORMAT_ARGB32, width, height, pitch),
            cairo_surface_destroy);
        std::unique_ptr<cairo_t, decltype(&cairo_destroy)> context(cairo_create(surface.get()), cairo_destroy);
        auto* cr = context.get();
        cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
        cairo_paint(cr);
        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
        if (yolo_) {
            drawBoxes(cr, results);
            cairo_translate(cr, 24, 24);
        } else if (width == thickness) {
            cairo_translate(cr, width, 0);
            cairo_rotate(cr, 1.5707963267948966);
        }
        cairo_set_source_rgba(cr, 0.035, 0.075, 0.12, 0.86);
        cairo_set_line_width(cr, 32);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_rectangle(cr, 16, 16, length - 32, thickness - 32);
        cairo_stroke_preserve(cr);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, 0.26, 0.93, 0.76);
        cairo_arc(cr, 28, 40, 7, 0, 6.284);
        cairo_fill(cr);
        const auto text = [cr](int x, int y, const char* value, bool label) {
            if (label)
                cairo_set_source_rgb(cr, 0.70, 0.80, 0.87);
            else
                cairo_set_source_rgb(cr, 1, 1, 1);
            cairo_select_font_face(cr, label ? "Noto Sans SC" : "DejaVu Sans",
                                   CAIRO_FONT_SLANT_NORMAL, label ? CAIRO_FONT_WEIGHT_NORMAL : CAIRO_FONT_WEIGHT_BOLD);
            cairo_set_font_size(cr, label ? 18 : 28);
            cairo_move_to(cr, x, y);
            cairo_show_text(cr, value);
        };
        text(50, 29, async_ ? "异步预览" : "同步预览", true);
        text(50, 63, path_, false);
        text(204, 29, "采集 FPS", true);
        text(204, 63, capture_, false);
        text(370, 29, "显示 FPS", true);
        text(370, 63, display_, false);
        text(536, 29, "主动跳帧", true);
        text(536, 63, drops_, false);
        cairo_surface_flush(surface.get());
        if (cairo_status(cr) != CAIRO_STATUS_SUCCESS || cairo_surface_status(surface.get()) != CAIRO_STATUS_SUCCESS)
            throw std::runtime_error("Failed to render preview OSD");
        if (yolo_)
            copyOverlay(pixels, pitch, results);
    }

    template <typename Visit>
    void overlayRegions(const std::vector<Detection>& boxes, Visit visit) const
    {
        const auto clipped = [&](int x, int y, int right, int bottom) {
            visit(std::max(0, x), std::max(0, y),
                  std::min<int>(width, right), std::min<int>(height, bottom));
        };
        clipped(0, 0, width, 110);
        for (const auto& b : boxes) {
            const int y = labelTop(b);
            clipped(0, y - 1, width, y + 43);
            clipped(b.left - 5, b.top - 5, b.right + 5, b.top + 5);
            clipped(b.left - 5, b.bottom - 5, b.right + 5, b.bottom + 5);
            clipped(b.left - 5, b.top, b.left + 5, b.bottom);
            clipped(b.right - 5, b.top, b.right + 5, b.bottom);
        }
    }

    void copyOverlay(uint8_t* pixels, uint32_t pitch, const Detections& results)
    {
        const auto copy = [&](int x, int y, int right, int bottom) {
            for (; y < bottom; ++y) {
                const auto offset = size_t(y) * pitch + x * 4;
                std::memcpy(pixels + offset, canvas_.data() + offset, (right - x) * 4);
            }
        };
        auto [slot, first] = previous_.try_emplace(pixels);
        if (first) {
            std::memcpy(pixels, canvas_.data(), canvas_.size());
        } else {
            // 当前缓冲中的旧框可能比画布落后一帧。
            overlayRegions(slot->second, copy);
            overlayRegions(results.boxes, copy);
        }
        slot->second = results.boxes;
    }

    static int labelTop(const Detection& b)
    {
        return b.top >= 152 ? b.top - 42 : std::max(110, b.top + 4);
    }

    static void drawBoxes(cairo_t* cr, const Detections& results)
    {
        cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 26);
        for (const auto& b : results.boxes) {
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
            cairo_rectangle(cr, x, y, w, 42);
            cairo_fill(cr);
            cairo_set_source_rgb(cr, 0.02, 0.09, 0.13);
            cairo_move_to(cr, x + 12, y + 30);
            cairo_show_text(cr, label);
        }
    }

    std::unordered_map<uint8_t*, std::vector<Detection>> previous_;
    std::vector<uint8_t> canvas_;
    std::vector<Detection> drawnBoxes_;
    unsigned generation_ = 0;
    char capture_[24] = "--", display_[24] = "--", drops_[24] = "0";
    const char* path_;
    bool async_, yolo_;
    Clock::time_point last_{};
    uint32_t lastCaptured_ = 0, lastDisplayed_ = 0;
};
