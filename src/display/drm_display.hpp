#pragma once

#include <cstdint>
#include <memory>
#include <string>

struct FrameBuffer {
    explicit FrameBuffer(int card);
    ~FrameBuffer();
    FrameBuffer(const FrameBuffer&) = delete;
    FrameBuffer& operator=(const FrameBuffer&) = delete;

    void allocateLinear(uint32_t width, uint32_t height, uint32_t format);
    uint8_t* mapPixels() const;
    void clear();

    const int drm;
    uint32_t id = 0, handle = 0, pitch = 0, width = 0, height = 0, format = 0;
    uint64_t size = 0;
    uint8_t* pixels = nullptr;
};

using DisplayBuffer = std::shared_ptr<FrameBuffer>;

class DsiOutput {
public:
    explicit DsiOutput(const std::string& device);
    ~DsiOutput();
    int fd() const;
    uint32_t width() const;
    uint32_t height() const;
    uint32_t flipSequence() const;

    void present(const DisplayBuffer& video, const DisplayBuffer& osd);
    void submit(const DisplayBuffer& video, const DisplayBuffer& osd);
    void waitFlip();
    void restore();

private:
    struct State;
    std::unique_ptr<State> state_;
};
