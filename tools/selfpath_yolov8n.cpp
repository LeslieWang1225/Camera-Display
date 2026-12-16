#include "yolo_detector.hpp"
#include <cstdio>

int main() try
{
    return YoloDetector{}.benchmark();
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
