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

// 基于 Rockchip 后处理改写，调整 DFL、分类抑制和坐标还原。
#include "yolo_decoder.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#ifdef __aarch64__
#include <arm_neon.h>
#endif
#include <stdexcept>

namespace yolo {
namespace {
constexpr int grid[] = {80, 40, 20};
constexpr float confidence = 0.25f;

// 用查表 softmax 求 16 个离散距离分量的期望值。
float distance(const int8_t* data, int cells, const ExpTable& table)
{
    int maximum = data[0];
    for (int i = 1; i < 16; ++i)
        maximum = std::max(maximum, int(data[i * cells]));

    float sum = 0, weighted = 0;
    for (int i = 0; i < 16; ++i) {
        const float weight = table[maximum - data[i * cells]];
        sum += weight;
        weighted += weight * i;
    }
    return weighted / sum;
}

int restore(float value, float pad, float scale, int limit)
{
    return std::lround(std::clamp((value - pad) * scale, 0.f, float(limit - 1)));
}
}

// Softmax 减去最大值后零点相消，量化差值为 0 到 255。
ExpTable makeExpTable(float scale)
{
    ExpTable table{};
    for (int i = 0; i < int(table.size()); ++i)
        table[i] = std::exp(-double(i) * scale);
    return table;
}

Decoder::Decoder(const Quantizations& quant, Layout layout) : layout_(layout), quant_(quant)
{
    const auto valid = [](const Quantization& q) {
        return std::isfinite(q.scale) && q.scale > 0 && q.zp >= -128 && q.zp <= 127;
    };
    if (!std::all_of(quant_.begin(), quant_.end(), valid))
        throw std::invalid_argument("Invalid INT8 quantization");
    int capacity = 0;
    for (int h = 0; h < 3; ++h) {
        tables_[h] = makeExpTable(quant_[3 * h].scale);
        const auto& q = quant_[3 * h + 2];
        // 预先把置信度门限转换到汇总分数的量化域。
        int threshold = -128;
        while (threshold < 128 && (threshold - q.zp) * q.scale < confidence)
            ++threshold;
        sumThreshold_[h] = threshold;
        capacity += grid[h] * grid[h];
    }
    boxes_.reserve(capacity);
    order_.reserve(capacity);
}

void Decoder::decodeHead(int head, const Tensors& data)
{
    const int base = head * 3;
    const auto* reg = data[base];
    const auto* cls = data[base + 1];
    const auto* sum = data[base + 2];
    const auto& cq = quant_[base + 1];
    const int threshold = sumThreshold_[head];
    const int width = grid[head], cells = width * width, stride = side / width;
    const bool packed = layout_ == Layout::Nc1hwc2x8;
    const int block = packed ? 8 : 1;
    for (int pos = 0; pos < cells; ++pos) {
        if (sum[pos * block] < threshold) continue;
        // 统一普通通道优先布局与八通道分块布局的寻址。
        const auto offset = [&](int c) {
            return packed ? (c / 8 * cells + pos) * 8 + c % 8 : c * cells + pos;
        };
        int id = 0, best = -128;
#ifdef __aarch64__
        if (packed) {
            // 每个八通道块只读一次，同分保留最小类别号。
            for (int c = 0; c < classes; c += 8) {
                const auto values = vld1_s8(cls + offset(c));
                const int value = vmaxv_s8(values);
                if (value <= best) continue;
                best = value;
                const uint8x8_t ids = {0, 1, 2, 3, 4, 5, 6, 7};
                id = c + vminv_u8(vorr_u8(ids, vmvn_u8(vceq_s8(values, vdup_n_s8(best)))));
            }
        } else
#endif
        {
            for (int c = 0; c < classes; ++c) {
                const int value = cls[offset(c)];
                if (value > best) {
                    best = value;
                    id = c;
                }
            }
        }
        const float score = (best - cq.zp) * cq.scale;
        if (score <= confidence) continue;
        float d[4];
        for (int k = 0; k < 4; ++k) {
            const auto* first = reg + offset(k * 16);
            if (packed) {
                // 每条边的 16 个分量分属两个通道块。
                int8_t bins[16];
                std::copy_n(first, 8, bins);
                std::copy_n(first + 8 * cells, 8, bins + 8);
                d[k] = distance(bins, 1, tables_[head]);
            } else {
                d[k] = distance(first, cells, tables_[head]);
            }
        }
        const float x = pos % width + 0.5f, y = pos / width + 0.5f;
        boxes_.push_back({(x - d[0]) * stride, (y - d[1]) * stride,
                          (x + d[2]) * stride, (y + d[3]) * stride, score, id});
    }
}

float Decoder::overlap(const Box& a, const Box& b)
{
    const float w = std::min(a.right, b.right) - std::max(a.left, b.left);
    const float h = std::min(a.bottom, b.bottom) - std::max(a.top, b.top);
    if (w <= 0 || h <= 0) return 0;
    const float area = (a.right - a.left) * (a.bottom - a.top) +
                       (b.right - b.left) * (b.bottom - b.top);
    return w * h / (area - w * h);
}

void Decoder::decode(const Tensors& data, const Transform& t, Results& results)
{
    if (t.targetWidth <= 0 || t.targetHeight <= 0 || !(t.scaleX > 0 && t.scaleY > 0))
        throw std::invalid_argument("Invalid detection transform");
    results.count = 0;
    boxes_.clear();
    for (int h = 0; h < 3; ++h) decodeHead(h, data);

    // 置信度相同时按生成顺序排序，保证抑制结果稳定。
    order_.resize(boxes_.size());
    std::iota(order_.begin(), order_.end(), 0);
    std::sort(order_.begin(), order_.end(), [&](int a, int b) {
        const auto x = boxes_[a].score, y = boxes_[b].score;
        return x == y ? a < b : x > y;
    });

    // 只与已经保留的同类框比较，复用排序数组前缀。
    for (int index : order_) {
        const auto& b = boxes_[index];
        bool suppressed = false;
        for (int i = 0; i < results.count; ++i) {
            const auto& kept = boxes_[order_[i]];
            if (kept.classId == b.classId && overlap(kept, b) > 0.45f) {
                suppressed = true;
                break;
            }
        }
        if (suppressed) continue;
        const Result box{restore(b.left, t.padX, t.scaleX, t.targetWidth),
                         restore(b.top, t.padY, t.scaleY, t.targetHeight),
                         restore(b.right, t.padX, t.scaleX, t.targetWidth),
                         restore(b.bottom, t.padY, t.scaleY, t.targetHeight), b.score, b.classId};
        if (box.left >= box.right || box.top >= box.bottom) continue;
        order_[results.count] = index;
        results.boxes[results.count++] = box;
        if (results.count == int(std::size(results.boxes))) break;
    }
}
}
