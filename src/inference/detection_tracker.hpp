#pragma once

#include "yolo_detector.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

// 按重叠度关联相邻检测，平滑坐标并延迟确认类别变化。
class DetectionTracker {
public:
    std::vector<Detection> update(const std::vector<Detection>& boxes)
    {
        struct Match { size_t track, box; float overlap; };
        std::vector<Match> matches;
        std::vector<bool> used(boxes.size());
        for (size_t i = 0; i < tracks_.size(); ++i) {
            ++tracks_[i].missed;
            for (size_t j = 0; j < boxes.size(); ++j) {
                const float overlap = iou(tracks_[i].raw, boxes[j]);
                if (overlap >= 0.25f)
                    matches.push_back({i, j, overlap});
            }
        }
        // 优先匹配重叠最大的组合，每条轨迹和每个检测框最多使用一次。
        std::stable_sort(matches.begin(), matches.end(),
                         [](const Match& a, const Match& b) { return a.overlap > b.overlap; });
        for (const auto& match : matches) {
            auto& track = tracks_[match.track];
            if (!track.missed || used[match.box])
                continue;
            used[match.box] = true;
            track.observe(boxes[match.box], match.overlap, rawChanges_, labelChanges_);
        }

        for (auto& track : tracks_) {
            if (track.missed)
                track.votes = 0;
        }
        // 短暂漏检时保留显示框，连续漏检超过两次才移除。
        tracks_.erase(std::remove_if(tracks_.begin(), tracks_.end(),
                                     [](const Track& track) { return track.missed > 2; }), tracks_.end());
        for (size_t i = 0; i < boxes.size(); ++i) {
            if (!used[i])
                tracks_.emplace_back(boxes[i], ++nextId_);
        }

        std::vector<Detection> result;
        for (const auto& track : tracks_) {
            auto box = track.display;
            box.left = std::lround(track.smoothed[0]);
            box.top = std::lround(track.smoothed[1]);
            box.right = std::lround(track.smoothed[2]);
            box.bottom = std::lround(track.smoothed[3]);
            result.push_back(std::move(box));
        }
        return result;
    }

    unsigned rawChanges() const { return rawChanges_; }
    unsigned labelChanges() const { return labelChanges_; }

private:
    static std::array<float, 4> coords(const Detection& box)
    {
        return {float(box.left), float(box.top), float(box.right), float(box.bottom)};
    }

    static float iou(const Detection& a, const Detection& b)
    {
        const int width = std::max(0, std::min(a.right, b.right) - std::max(a.left, b.left));
        const int height = std::max(0, std::min(a.bottom, b.bottom) - std::max(a.top, b.top));
        const int intersection = width * height;
        const int areaA = (a.right - a.left) * (a.bottom - a.top);
        const int areaB = (b.right - b.left) * (b.bottom - b.top);
        return float(intersection) / (areaA + areaB - intersection);
    }

    struct Track {
        Detection raw, display;
        std::array<float, 4> smoothed;
        unsigned missed = 0, votes = 0;
        std::string candidate;

        Track(const Detection& box, unsigned id) : raw(box), display(box), smoothed(coords(box))
        {
            display.trackId = id;
        }

        void observe(const Detection& box, float overlap, unsigned& rawChanges, unsigned& labelChanges)
        {
            missed = 0;
            rawChanges += raw.name != box.name;
            raw = box;
            // 小幅抖动慢更新，大幅移动快跟随。
            const float alpha = std::clamp(0.30f + 0.9f * (1 - overlap), 0.30f, 0.85f);
            const auto next = coords(box);
            for (size_t i = 0; i < smoothed.size(); ++i)
                smoothed[i] += alpha * (next[i] - smoothed[i]);

            if (display.name == box.name) {
                votes = 0;
                display.score += 0.35f * (box.score - display.score);
                return;
            }
            // 新类别需连续匹配四次，减少类别标签闪烁。
            if (candidate != box.name) {
                candidate = box.name;
                votes = 0;
            }
            // 使用当前显示类别的置信度，换类时同步更新。
            if (++votes >= 4) {
                display.name = box.name;
                display.score = box.score;
                votes = 0;
                ++labelChanges;
            }
        }
    };

    std::vector<Track> tracks_;
    unsigned nextId_ = 0, rawChanges_ = 0, labelChanges_ = 0;
};
