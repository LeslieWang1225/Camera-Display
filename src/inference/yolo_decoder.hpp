#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace yolo {
constexpr int classes = 80;
constexpr int side = 640;
constexpr int outputCount = 9;

// 仿射量化参数：实数值为（量化值 - zp）× scale。
struct Quantization {
    int zp;
    float scale;
};

// 先减去模型输入的填充，再按各轴比例映射到目标画面。
struct Transform {
    int targetWidth, targetHeight;
    float padX, padY, scaleX, scaleY;
};

struct Result {
    int left, top, right, bottom;
    float score;
    int classId;
};

struct Results {
    int count = 0;
    Result boxes[128];
};

// 三个尺度各包含回归、分类和分数汇总张量，按此顺序排列。
using Tensors = std::array<const int8_t*, outputCount>;
using Quantizations = std::array<Quantization, outputCount>;
using ExpTable = std::array<float, 256>;

ExpTable makeExpTable(float scale);

enum class Layout { Nchw, Nc1hwc2x8 };

// 解码 INT8 检测头，完成 DFL、同类框抑制与坐标还原。
class Decoder {
public:
    explicit Decoder(const Quantizations& quant, Layout layout = Layout::Nchw);
    void decode(const Tensors& data, const Transform& transform, Results& results);

private:
    struct Box {
        float left, top, right, bottom, score;
        int classId;
    };
    void decodeHead(int head, const Tensors& data);
    static float overlap(const Box& a, const Box& b);

    Layout layout_;
    Quantizations quant_;
    std::array<int, 3> sumThreshold_;
    std::array<ExpTable, 3> tables_;
    std::vector<Box> boxes_;
    std::vector<int> order_;
};
}
