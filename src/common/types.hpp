#pragma once

#include <cstdint>
#include <vector>

namespace linuxrdp {

struct Rect {
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;

    int64_t area() const {
        return static_cast<int64_t>(width) * static_cast<int64_t>(height);
    }

    bool empty() const {
        return width <= 0 || height <= 0;
    }
};

struct CapturedFrame {
    const uint8_t* bgra_data = nullptr;
    int32_t width = 0;
    int32_t height = 0;
    int32_t stride = 0;
    std::vector<Rect> dirty_rects;
    bool full_frame = false;
};

} // namespace linuxrdp
