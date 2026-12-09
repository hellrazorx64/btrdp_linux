#pragma once

#include <cstdint>
#include <vector>

extern "C" {
#include <libswscale/swscale.h>
#include <x264.h>
}

namespace linuxrdp {

struct EncodedH264Frame {
    std::vector<uint8_t> annexb_data;
    bool is_keyframe = false;
    int32_t qp = 24;
};

class H264Encoder {
public:
    H264Encoder() = default;
    ~H264Encoder();

    H264Encoder(const H264Encoder&) = delete;
    H264Encoder& operator=(const H264Encoder&) = delete;

    bool init(int32_t width, int32_t height, int32_t fps = 60,
              int32_t max_bitrate_kbps = 3000, bool super_mode = false);
    void shutdown();

    bool encode_bgra(
        const uint8_t* bgra,
        int32_t stride,
        int32_t target_qp,
        bool force_keyframe,
        EncodedH264Frame& out);

private:
    int32_t width_ = 0;
    int32_t height_ = 0;
    int64_t pts_ = 0;

    SwsContext* sws_ = nullptr;
    x264_t* encoder_ = nullptr;
    x264_picture_t pic_in_{};
    bool pic_allocated_ = false;
};

} // namespace linuxrdp
