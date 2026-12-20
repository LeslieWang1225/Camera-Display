#include "inference/yolo_decoder.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>

#ifdef NDEBUG
#error "Run the decoder tests with assertions enabled"
#endif

int main()
{
    yolo::Quantizations quant{};
    yolo::Tensors data{};
    std::vector<int8_t> buffers[yolo::outputCount];
    for (int h = 0; h < 3; ++h) {
        const int base = h * 3, grid = 80 >> h;
        const float scale = 0.0625f * (h + 1);
        const auto table = yolo::makeExpTable(scale);
        for (int i = 0; i < 256; ++i)
            assert(std::abs(table[i] - std::exp(-double(i) * scale)) < 1e-5);
        for (int c = 0; c < 3; ++c) {
            const int channels[] = {64, 80, 1};
            buffers[base + c].resize(grid * grid * channels[c]);
            data[base + c] = buffers[base + c].data();
            quant[base + c] = c ? yolo::Quantization{0, 1.f / 128} : yolo::Quantization{-17, scale};
        }
    }
    // 非法量化参数必须在建表前拒绝。
    for (auto bad : {yolo::Quantization{128, 1.f}, yolo::Quantization{0, 0.f},
                     yolo::Quantization{0, std::numeric_limits<float>::infinity()}}) {
        auto invalid = quant;
        invalid.back() = bad;
        try {
            yolo::Decoder rejected(invalid);
            assert(false);
        } catch (const std::invalid_argument&) {}
    }
    yolo::Decoder decoder(quant);
    const yolo::Transform t{1080, 1920, 140, 0, 3, 3};
    yolo::Results result;
    auto add = [&](int x, int label, int score) {
        const int pos = 40 * 80 + x;
        buffers[1][label * 6400 + pos] = score;
        buffers[2][pos] = score;
    };
    // 均匀 DFL 产生半径 60 的框，故意打乱分数顺序。
    add(38, 2, 80);
    add(39, 5, 110);
    add(40, 2, 100);
    add(60, 1, 32);
    decoder.decode(data, t, result);
    assert(result.count == 2 && result.boxes[0].classId == 5 && result.boxes[1].classId == 2);
    assert(result.boxes[1].left == 372 && result.boxes[1].score == 100.f / 128);
    decoder.decode(data, {300, 500, 0, 0, 0.5f, 1.25f}, result);
    assert(result.boxes[0].left == 128 && result.boxes[0].top == 330);
    decoder.decode(data, {300, 500, 0.75f, 0, 1, 1}, result);
    assert(result.boxes[0].left == 255 && result.boxes[0].right == 299);
    std::fill(buffers[2].begin(), buffers[2].end(), 0);
    decoder.decode(data, t, result);
    assert(result.count == 0);
    // 极端量化值和大量同分候选，按原始网格顺序截取。
    std::fill(buffers[0].begin(), buffers[0].end(), -128);
    for (int k = 0; k < 4; ++k)
        std::fill_n(buffers[0].begin() + (16 * k + 1) * 6400, 6400, 127);
    std::fill_n(buffers[1].begin(), 6400, 120);
    std::fill_n(buffers[2].begin(), 6400, 120);
    decoder.decode(data, t, result);
    assert(result.count == 128 && result.boxes[0].left == 0 && result.boxes[0].right == 24);
    // 覆盖跨块类别、DFL 后半块和单通道填充。
    std::vector<int8_t> packed[9];
    yolo::Tensors native{};
    yolo::Decoder blocked(quant, yolo::Layout::Nc1hwc2x8);
    for (int h = 0; h < 3; ++h) {
        for (auto& b : buffers) std::fill(b.begin(), b.end(), 0);
        const int grid = 80 >> h, cells = grid * grid, pos = cells / 2 + grid / 2;
        buffers[3 * h][13 * cells + pos] = 110;
        buffers[3 * h + 1][79 * cells + pos] = 115;
        buffers[3 * h + 2][pos] = 115;
        for (int i = 0; i < 9; ++i) {
            const int w = 80 >> (i / 3), n = w * w;
            packed[i].assign(i % 3 == 2 ? 16 * n : buffers[i].size(), 127);
            for (int j = 0; j < int(buffers[i].size()); ++j) {
                const int c = j / n;
                packed[i][(c / 8 * n + j % n) * 8 + c % 8] = buffers[i][j];
            }
            native[i] = packed[i].data();
        }
        yolo::Results actual;
        decoder.decode(data, t, result);
        blocked.decode(native, t, actual);
        assert(actual.count == 1 && result.count == 1);
        const auto& a = actual.boxes[0];
        const auto& b = result.boxes[0];
        assert(a.classId == 79 && a.score == b.score && a.left == b.left &&
               a.top == b.top && a.right == b.right && a.bottom == b.bottom);
        packed[3 * h + 1][(cells + pos) * 8 + 3] = 115;
        packed[3 * h + 1][(cells + pos) * 8 + 7] = 115;
        blocked.decode(native, t, actual);
        assert(actual.count == 1 && actual.boxes[0].classId == 11);
    }
    std::puts("PASS: NC1HWC2, LUT, class-aware NMS, threshold, projection, clipping, reuse");
}
