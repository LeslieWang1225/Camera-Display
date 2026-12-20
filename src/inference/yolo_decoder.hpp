#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace yolo {
constexpr int classes = 80;
constexpr int side = 640;
constexpr int outputCount = 9;

struct Quantization {
    int zp;
    float scale;
};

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

using Tensors = std::array<const int8_t*, outputCount>;
using Quantizations = std::array<Quantization, outputCount>;
using ExpTable = std::array<float, 256>;

ExpTable makeExpTable(float scale);

enum class Layout { Nchw, Nc1hwc2x8 };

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
