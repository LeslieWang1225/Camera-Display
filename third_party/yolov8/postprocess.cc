// Copyright (c) 2021 by Rockchip Electronics Co., Ltd. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// 针对 RK3568 的 YOLOv8n INT8 三尺度输出精简。
#include "postprocess.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <numeric>
#include <vector>

namespace yolo {
namespace {
struct Box {
    float x, y, w, h;
    int classId;
};

int threshold(const rknn_tensor_attr& attr)
{
    return static_cast<int>(std::clamp(0.25f / attr.scale + attr.zp, -128.f, 127.f));
}

// 每条边由 16 个量化值解码为网格距离。
float distance(const int8_t* data, int cells, const rknn_tensor_attr& attr)
{
    float weights[16], sum = 0, value = 0;
    for (int i = 0; i < 16; ++i) {
        const float logit = (data[i * cells] - attr.zp) * attr.scale;
        weights[i] = std::exp(static_cast<double>(logit));
        sum += weights[i];
    }
    for (int i = 0; i < 16; ++i)
        value += weights[i] / sum * i;
    return value;
}

void decodeHead(const rknn_tensor_attr* attrs, const rknn_output* outputs,
                std::vector<Box>& boxes, std::vector<float>& scores)
{
    const auto* reg = static_cast<const int8_t*>(outputs[0].buf);
    const auto* cls = static_cast<const int8_t*>(outputs[1].buf);
    const auto* sum = static_cast<const int8_t*>(outputs[2].buf);
    const int grid = attrs[0].dims[2], cells = grid * grid, stride = side / grid;
    const int minScore = threshold(attrs[1]), minSum = threshold(attrs[2]);

    for (int pos = 0; pos < cells; ++pos) {
        if (sum[pos] < minSum)
            continue;
        int best = minScore, id = -1;
        for (int c = 0; c < classes; ++c) {
            const int score = cls[c * cells + pos];
            if (score > best) {
                best = score;
                id = c;
            }
        }
        if (id < 0)
            continue;

        float d[4];
        for (int k = 0; k < 4; ++k)
            d[k] = distance(reg + pos + k * 16 * cells, cells, attrs[0]);
        const int x = pos % grid, y = pos / grid;
        const float left = (x - d[0] + 0.5) * stride;
        const float top = (y - d[1] + 0.5) * stride;
        const float right = (x + d[2] + 0.5) * stride;
        const float bottom = (y + d[3] + 0.5) * stride;
        boxes.push_back({left, top, right - left, bottom - top, id});
        scores.push_back((best - attrs[1].zp) * attrs[1].scale);
    }
}

// 保留原快速排序的同分顺序。
void sortScores(std::vector<float>& scores, std::vector<int>& order, int left, int right)
{
    if (left >= right)
        return;
    int low = left, high = right;
    const float key = scores[left];
    const int index = order[left];
    while (low < high) {
        while (low < high && scores[high] <= key)
            --high;
        scores[low] = scores[high];
        order[low] = order[high];
        while (low < high && scores[low] >= key)
            ++low;
        scores[high] = scores[low];
        order[high] = order[low];
    }
    scores[low] = key;
    order[low] = index;
    sortScores(scores, order, left, low - 1);
    sortScores(scores, order, low + 1, right);
}

float overlap(const Box& a, const Box& b)
{
    const float ax = a.x + a.w, ay = a.y + a.h, bx = b.x + b.w, by = b.y + b.h;
    const float w = std::max(0.0, double(std::min(ax, bx)) - std::max(a.x, b.x) + 1.0);
    const float h = std::max(0.0, double(std::min(ay, by)) - std::max(a.y, b.y) + 1.0);
    const float intersection = w * h;
    const float area = (ax - a.x + 1.0) * (ay - a.y + 1.0) +
                       (bx - b.x + 1.0) * (by - b.y + 1.0) - intersection;
    return area <= 0 ? 0 : intersection / area;
}

int restore(float value)
{
    // 与原实现一致，先取整再还原竖屏坐标。
    return static_cast<int>(std::clamp(value, 0.f, float(side))) / (1.f / 3);
}
}

void decode(const rknn_tensor_attr (&attrs)[outputCount], const rknn_output (&outputs)[outputCount],
            int padding, Results& results)
{
    results.count = 0;
    std::vector<Box> boxes;
    std::vector<float> scores;
    for (int i = 0; i < outputCount; i += 3)
        decodeHead(attrs + i, outputs + i, boxes, scores);

    const int count = boxes.size();
    std::vector<int> order(count);
    std::iota(order.begin(), order.end(), 0);
    sortScores(scores, order, 0, count - 1);

    // 沿用厂商 NMS 的遍历顺序：按原始位置分组，按排序索引取框，允许跨类别抑制。
    for (int c = 0; c < classes; ++c) {
        for (int i = 0; i < count; ++i) {
            if (order[i] < 0 || boxes[i].classId != c)
                continue;
            for (int j = i + 1; j < count; ++j) {
                if (order[j] >= 0 && overlap(boxes[order[i]], boxes[order[j]]) > 0.45f)
                    order[j] = -1;
            }
        }
    }
    for (int i = 0; i < count && results.count < int(std::size(results.boxes)); ++i) {
        if (order[i] < 0)
            continue;
        const auto& box = boxes[order[i]];
        const float x = box.x - padding;
        results.boxes[results.count++] = {restore(x), restore(box.y), restore(x + box.w),
                                           restore(box.y + box.h), scores[i], box.classId};
    }
}
}
