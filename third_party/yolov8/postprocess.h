#pragma once

#include "rknn_api.h"

namespace yolo {
constexpr int classes = 80;
constexpr int side = 640;
constexpr int outputCount = 9;

struct Result {
    int left, top, right, bottom;
    float score;
    int classId;
};

struct Results {
    int count = 0;
    Result boxes[128];
};

void decode(const rknn_tensor_attr (&attrs)[outputCount], const rknn_output (&outputs)[outputCount],
            int padding, Results& results);
}
