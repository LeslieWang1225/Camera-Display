#include "osd_renderer.hpp"
#include "display_preview.hpp"
#include "pipeline_profile.hpp"

#include <QImage>
#include <QPainter>
#include <QCache>
#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace {
using Clock = std::chrono::steady_clock;
constexpr int length = 704, thickness = 80;

QFont font(const char* family, int size, bool bold)
{
    QFont value(family);
    value.setPixelSize(size);
    value.setBold(bold);
    return value;
}

// 小幅坐标与分数变化沿用旧图层，降低无明显变化时的绘制频率。
bool sameOverlay(const std::vector<Detection>& painted, const std::vector<Detection>& latest)
{
    return painted.size() == latest.size() &&
           std::equal(painted.begin(), painted.end(), latest.begin(), [](const Detection& a, const Detection& b) {
               return a.trackId == b.trackId && a.name == b.name &&
                      std::abs(a.left - b.left) < 4 && std::abs(a.top - b.top) < 4 &&
                      std::abs(a.right - b.right) < 4 && std::abs(a.bottom - b.bottom) < 4 &&
                      std::abs(a.score - b.score) < 0.04f;
           });
}

// 每个显示槽独立记录旧框区域和待同步的界面区域。
struct Layer {
    uint8_t* pixels = nullptr;
    uint32_t pitch = 0;
    QRegion prevBoxRects;
    QRegion pendingBars;
    uint64_t uiVersion = 0;

    size_t copy(const QImage& image, const QRect& rect, int dy = 0)
    {
        const int bytes = rect.width() * 4;
        for (int y = rect.top(); y <= rect.bottom(); ++y)
            std::memcpy(pixels + size_t(y + dy) * pitch + rect.x() * 4,
                        image.constScanLine(y) + rect.x() * 4, bytes);
        return size_t(bytes) * rect.height();
    }

    // 裁剪后复制图像条带，repeat 允许用同一源行填充竖边。
    size_t strip(const QImage& image, QRect dst, QRect clip, int sourceY = 0, bool repeat = false, int sourceX = 0)
    {
        const auto area = dst.intersected(clip);
        if (area.isEmpty()) return 0;
        auto* out = pixels + size_t(area.y()) * pitch + area.x() * 4;
        const auto* in = image.constScanLine(sourceY + (repeat ? 0 : area.y() - dst.y()))
                         + (sourceX + area.x() - dst.x()) * 4;
        const auto stride = repeat ? 0 : image.bytesPerLine();
        const int bytes = area.width() * 4;
        for (int i = 0; i < area.height(); ++i) {
            if (bytes == 32) std::memcpy(out, in, 32);
            else std::memcpy(out, in, bytes);
            out += pitch;
            in += stride;
        }
        return size_t(bytes) * area.height();
    }

    size_t erase(const QRegion& dirty)
    {
        size_t bytes = 0;
        for (const auto& rect : dirty) {
            auto* out = pixels + size_t(rect.y()) * pitch + rect.x() * 4;
            const int n = rect.width() * 4;
            for (int i = 0; i < rect.height(); ++i) {
                if (n == 32) std::memset(out, 0, 32);
                else std::memset(out, 0, n);
                out += pitch;
            }
            bytes += size_t(n) * rect.height();
        }
        return bytes;
    }

    // 紧排存放的顶栏和底栏分别映射到屏幕顶部与底部。
    size_t copyPanel(const QImage& image, int header, int height)
    {
        size_t bytes = 0;
        for (const auto& r : pendingBars) {
            const QRect top = r.intersected(QRect(0, 0, image.width(), header));
            if (!top.isEmpty()) bytes += copy(image, top);
            const QRect bottom = r.intersected(QRect(0, header, image.width(), image.height() - header));
            if (!bottom.isEmpty()) bytes += copy(image, bottom, height - image.height());
        }
        pendingBars = {};
        return bytes;
    }
};
}

struct OsdRenderer::State {
    std::array<Layer, 3> layers;
    QImage bar, barBase;
    QHash<QChar, QImage> digits;
    int height = 0;
    QCache<QString, QImage> labels{64};
    QCache<int, QImage> borders{32};
    struct Patch { QImage image; QRect rect; int row; bool repeat; int column; };
    std::vector<Patch> patches;
    const QImage* panelBars = nullptr;
    QRect barRect, viewport;
    QRegion regions;
    std::vector<Detection> drawn;
    unsigned generation = 0, captured = 0, displayed = 0;
    uint64_t uiVersion = 1;
    Clock::time_point last{};
    const QFont label = font("DejaVu Sans", 26, true);
    const QFont title = font("Noto Sans SC", 18, false);
    const QFont value = font("DejaVu Sans", 28, true);
    const QPen outline{QColor(0, 0, 0, 166), 7};
    const QPen edge{QColor(31, 255, 176), 4};
    PipelineProfile clear, draw, copyBoxes, copyBars, writes;
    size_t barBytes = 0, boxBytes = 0;
    unsigned barUpdates = 0;

    void prepareBar(const char* path, bool async)
    {
        barBase = QImage(barRect.size(), QImage::Format_ARGB32_Premultiplied);
        barBase.fill(Qt::transparent);
        QPainter p(&barBase);
        p.setRenderHint(QPainter::Antialiasing);
        const QColor background(9, 19, 31, 219);
        p.setPen(QPen(background, 32, Qt::SolidLine, Qt::SquareCap, Qt::RoundJoin));
        p.setBrush(background);
        p.drawRect(16, 16, length - 32, thickness - 32);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(66, 237, 194));
        p.drawEllipse(QPoint(28, 40), 7, 7);
        p.setPen(QColor(179, 204, 222));
        p.setFont(title);
        p.drawText(50, 29, async ? "异步预览" : "同步预览");
        p.drawText(204, 29, "采集 FPS");
        p.drawText(370, 29, "显示 FPS");
        p.drawText(536, 29, "主动跳帧");
        p.setPen(Qt::white);
        p.setFont(value);
        p.drawText(50, 63, path);
        for (auto c : QStringLiteral("0123456789.-")) {
            auto& glyph = digits[c];
            glyph = QImage(p.fontMetrics().horizontalAdvance(c), 40, barBase.format());
            glyph.fill(Qt::transparent);
            QPainter g(&glyph);
            g.setPen(Qt::white);
            g.setFont(value);
            g.drawText(0, 28, c);
        }
    }

    void drawBar(const QString& capture, const QString& display, const QString& drops)
    {
        bar = barBase.copy();
        QPainter p(&bar);
        auto number = [&](int x, const QString& text) {
            for (auto c : text) {
                const auto& glyph = digits[c];
                p.drawImage(x, 35, glyph);
                x += glyph.width();
            }
        };
        number(204, capture);
        number(370, display);
        number(536, drops);
    }

    void patch(const QImage& image, QRect rect, int row = 0, bool repeat = false, int column = 0)
    {
        if (rect.isEmpty()) return;
        patches.push_back({image, rect, row, repeat, column});
        regions += rect;
    }

    // 上下边各缓存 8 行，左右边复用中间一行，避免分配整框画布。
    void border(const Detection& b)
    {
        const int w = b.right - b.left;
        const int h = b.bottom - b.top;
        if (w <= 0 || h <= 0) return;
        const int key = w * 16 + std::min(h, 9);
        auto* image = borders.object(key);
        if (!image) {
            image = new QImage(w + 8, std::min(h, 9) + 8, QImage::Format_ARGB32_Premultiplied);
            image->fill(Qt::transparent);
            QPainter p(image);
            const QRect box(4, 4, w, std::min(h, 9));
            p.setPen(outline);
            p.drawRect(box);
            p.setPen(edge);
            p.drawRect(box);
            borders.insert(key, image);
        }
        const int x = b.left - 4, y = b.top - 4;
        if (h <= 9) {
            patch(*image, {x, y, w + 8, h + 8});
            return;
        }
        patch(*image, {x, y, w + 8, 8});
        patch(*image, {x, b.bottom - 4, w + 8, 8}, 9);
        if (w <= 8) {
            patch(*image, {x, y + 8, w + 8, h - 8}, 8, true);
        } else {
            patch(*image, {x, y + 8, 8, h - 8}, 8, true);
            patch(*image, {b.right - 4, y + 8, 8, h - 8}, 8, true, w);
        }
    }

    // 将边框和标签组织为小块，最终只向有效视口复制。
    void drawBoxes(const std::vector<Detection>& boxes)
    {
        patches.clear();
        regions = {};
        for (const auto& b : boxes) {
            border(b);
            char text[96];
            std::snprintf(text, sizeof(text), "#%u %s %.0f%%", b.trackId, b.name.c_str(), b.score * 100);
            const auto name = QString::fromUtf8(text);
            auto* tag = labels.object(name);
            if (!tag) {
                const int w = QFontMetrics(label).horizontalAdvance(name) + 24;
                tag = new QImage(w, 42, QImage::Format_ARGB32_Premultiplied);
                tag->fill(edge.color());
                QPainter p(tag);
                p.setFont(label);
                p.setPen(QColor(5, 23, 33));
                p.drawText(12, 30, name);
                labels.insert(name, tag);
            }
            const int y = b.top >= 152 ? b.top - 42 : std::max(110, b.top + 4);
            patch(*tag, {std::min(b.left, viewport.width() - tag->width()), y, tag->width(), 42});
        }
        regions &= viewport;
    }

    // 图层版本落后时补齐状态栏，版本一致则跳过复制。
    size_t syncBar(Layer& layer)
    {
        if (layer.uiVersion == uiVersion) return 0;
        layer.uiVersion = uiVersion;
        if (panelBars) return layer.copyPanel(*panelBars, viewport.top(), height);
        return layer.strip(bar, barRect, viewport);
    }
};

OsdRenderer::OsdRenderer(const char* path, bool async, bool boxes,
                         unsigned panelWidth, unsigned panelHeight, PreviewPanel* panel)
    : width(boxes ? panelWidth : length),
      height(boxes ? panelHeight : thickness),
      path_(boxes ? "YOLOv8n" : path), async_(async), boxes_(boxes), panel_(panel) {}

OsdRenderer::~OsdRenderer() = default;

void OsdRenderer::prepare(int slot, uint8_t* pixels, uint32_t pitch, bool detecting)
{
    if (!pixels || pitch < width * 4) throw std::runtime_error("Invalid OSD buffer");
    if (!state_) {
        state_ = std::make_unique<State>();
        auto& s = *state_;
        s.height = height;
        s.viewport = QRect(0, 0, width, height);
        if (panel_) {
            QRegion dirty;
            s.panelBars = &panel_->paint(0, 0, 0, detecting, dirty);
            if (s.panelBars->width() != int(width) || s.panelBars->height() > int(height))
                throw std::runtime_error("Invalid OSD panel");
            s.viewport = QRect(0, panel_->headerHeight(), width, height - s.panelBars->height());
        } else {
            s.barRect = boxes_ ? QRect(24, 24, length, thickness) : s.viewport;
            s.prepareBar(path_, async_);
            s.drawBar("--", "--", "0");
        }
    }
    auto& layer = state_->layers.at(slot);
    layer.pixels = pixels;
    layer.pitch = pitch;
    if (boxes_)
        for (unsigned y = 0; y < height; ++y)
            std::memset(pixels + size_t(y) * pitch, 0, width * 4);
    if (panel_) layer.pendingBars = state_->panelBars->rect();
    state_->syncBar(layer);
}

bool OsdRenderer::update(int slot, unsigned captured, unsigned displayed, unsigned skipped,
                         const Detections& results, bool detecting, bool force)
{
    auto& s = *state_;
    const auto now = Clock::now();
    const double seconds = std::chrono::duration<double>(now - s.last).count();
    const bool stats = !s.captured || seconds >= 1.0;
    // 非强制刷新且统计未到期时，结果未更新或视觉变化很小就复用图层。
    if (!force && !stats && (s.generation == results.generation || sameOverlay(s.drawn, results.boxes)))
        return false;

    if (stats || force) {
        // 周期刷新更新统计，强制刷新立即反映检测开关等交互变化。
        if (panel_) {
            QRegion dirty;
            s.panelBars = &panel_->paint(captured, displayed, results.generation, detecting, dirty);
            // 某个槽可能跨过多次刷新，累积到下次可写时一次补齐。
            for (auto& target : s.layers) target.pendingBars |= dirty;
        } else if (s.captured && seconds > 0) {
            s.drawBar(QString::number((captured - s.captured) / seconds, 'f', 1),
                      QString::number((displayed - s.displayed) / seconds, 'f', 1), QString::number(skipped));
        }
        ++s.uiVersion;
        s.last = now;
        s.captured = captured;
        s.displayed = displayed;
    }
    s.drawn = results.boxes;
    s.generation = results.generation;
    if (boxes_) s.drawBoxes(s.drawn);
    const auto drawn = Clock::now();
    auto& layer = s.layers.at(slot);
    // 仅清除旧框独占区域，当前框覆盖区域随后直接重绘。
    const auto stale = layer.prevBoxRects - s.regions;
    size_t bytes = layer.erase(stale);
    const auto cleared = Clock::now();
    for (const auto& patch : s.patches)
        bytes += layer.strip(patch.image, patch.rect, s.viewport, patch.row, patch.repeat, patch.column);
    if (!panel_ && (stale.intersects(s.barRect) || s.regions.intersects(s.barRect)))
        layer.uiVersion = 0;
    layer.prevBoxRects = s.regions;
    const auto copied = Clock::now();
    const auto barBytes = s.syncBar(layer);
    if (s.draw.enabled) {
        s.clear.add(profileMs(drawn, cleared));
        s.draw.add(profileMs(now, drawn));
        s.copyBoxes.add(profileMs(cleared, copied));
        s.copyBars.add(profileMs(copied, Clock::now()));
        s.writes.add(bytes + barBytes);
        s.barBytes += barBytes;
        s.boxBytes += bytes;
        if (barBytes) ++s.barUpdates;
    }
    return true;
}

void OsdRenderer::printProfile() const
{
    if (!state_ || !state_->draw.enabled) return;
    auto& s = *state_;
    s.clear.print("osd_clear");
    s.draw.print("osd_draw");
    s.copyBoxes.print("osd_copy_boxes");
    s.copyBars.print("osd_copy_bars");
    s.writes.print("osd_write_bytes");
    std::printf("profile osd bar_writes=%u bar_bytes=%zu box_bytes=%zu\n",
                s.barUpdates, s.barBytes, s.boxBytes);
}
