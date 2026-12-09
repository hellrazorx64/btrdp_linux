#include "encoder/h264_encoder.hpp"

#include <cstring>
#include <iostream>

namespace linuxrdp {

H264Encoder::~H264Encoder() {
    shutdown();
}

bool H264Encoder::init(int32_t width, int32_t height, int32_t fps,
                       int32_t max_bitrate_kbps, bool super_mode) {
    shutdown();

    // H.264 YUV420P requires even dimensions.
    width_ = width & ~1;
    height_ = height & ~1;
    pts_ = 0;

    sws_ = sws_getContext(
        width_, height_, AV_PIX_FMT_BGRA,
        width_, height_, AV_PIX_FMT_YUVJ420P,
        SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws_) {
        std::cerr << "[h264] sws_getContext failed\n";
        return false;
    }

    // Use full-range (0-255) BT.709 so blacks/whites match the native desktop
    // instead of looking washed out from TV/limited range (16-235).
    const int* coeffs = sws_getCoefficients(SWS_CS_ITU709);
    sws_setColorspaceDetails(
        sws_,
        coeffs, 1,   // src: full range
        coeffs, 1,   // dst: full range
        0, 1 << 16, 1 << 16);

    x264_param_t param{};
    const char* preset = super_mode ? "superfast" : "ultrafast";
    if (x264_param_default_preset(&param, preset, "zerolatency") < 0) {
        std::cerr << "[h264] x264_param_default_preset failed\n";
        shutdown();
        return false;
    }

    param.i_csp = X264_CSP_I420;
    param.i_width = width_;
    param.i_height = height_;
    param.i_fps_num = static_cast<uint32_t>(fps);
    param.i_fps_den = 1;
    param.b_vfr_input = 0;
    param.b_repeat_headers = 1;
    param.b_annexb = 1;
    param.i_keyint_max = fps * 2;
    param.rc.i_rc_method = X264_RC_CRF;
    if (super_mode) {
        param.b_sliced_threads = 1;
        param.rc.f_rf_constant = 19.0f;
        param.rc.f_rf_constant_max = 28.0f;
        int32_t super_kbps = std::max(max_bitrate_kbps, 12000);
        param.rc.i_vbv_max_bitrate = super_kbps;
        param.rc.i_vbv_buffer_size = super_kbps * 2;
    } else {
        param.rc.f_rf_constant = 25.0f;
        param.rc.f_rf_constant_max = 38.0f;
        if (max_bitrate_kbps > 0) {
            param.rc.i_vbv_max_bitrate = max_bitrate_kbps;
            param.rc.i_vbv_buffer_size = max_bitrate_kbps / 2;
        }
    }
    param.vui.b_fullrange = 1;
    param.vui.i_colorprim = 1;  // BT.709
    param.vui.i_transfer = 1;   // BT.709
    param.vui.i_colmatrix = 1;  // BT.709
    param.i_log_level = X264_LOG_WARNING;

    const char* profile = super_mode ? "high" : "baseline";
    if (x264_param_apply_profile(&param, profile) < 0) {
        std::cerr << "[h264] x264_param_apply_profile failed\n";
        shutdown();
        return false;
    }

    if (x264_picture_alloc(&pic_in_, X264_CSP_I420, width_, height_) < 0) {
        std::cerr << "[h264] x264_picture_alloc failed\n";
        shutdown();
        return false;
    }
    pic_allocated_ = true;

    encoder_ = x264_encoder_open(&param);
    if (!encoder_) {
        std::cerr << "[h264] x264_encoder_open failed\n";
        shutdown();
        return false;
    }

    std::cout << "[h264] Initialized x264 zerolatency encoder: "
              << width_ << "x" << height_ << " @" << fps << "fps\n";
    return true;
}

void H264Encoder::shutdown() {
    if (encoder_) {
        x264_encoder_close(encoder_);
        encoder_ = nullptr;
    }
    if (pic_allocated_) {
        x264_picture_clean(&pic_in_);
        pic_allocated_ = false;
    }
    if (sws_) {
        sws_freeContext(sws_);
        sws_ = nullptr;
    }
}

bool H264Encoder::encode_bgra(
    const uint8_t* bgra,
    int32_t stride,
    int32_t target_qp,
    bool force_keyframe,
    EncodedH264Frame& out) {

    if (!encoder_ || !sws_ || !bgra) {
        return false;
    }

    const uint8_t* src_slices[1] = {bgra};
    int src_strides[1] = {stride};

    sws_scale(
        sws_,
        src_slices,
        src_strides,
        0,
        height_,
        pic_in_.img.plane,
        pic_in_.img.i_stride);

    pic_in_.i_pts = pts_++;
    pic_in_.i_type = force_keyframe ? X264_TYPE_IDR : X264_TYPE_AUTO;
    pic_in_.i_qpplus1 = target_qp;

    x264_nal_t* nals = nullptr;
    int num_nals = 0;
    x264_picture_t pic_out{};

    int frame_size = x264_encoder_encode(encoder_, &nals, &num_nals, &pic_in_, &pic_out);
    if (frame_size <= 0 || !nals) {
        return false;
    }

    out.annexb_data.resize(static_cast<size_t>(frame_size));
    std::memcpy(out.annexb_data.data(), nals[0].p_payload, static_cast<size_t>(frame_size));
    out.is_keyframe = (pic_out.b_keyframe != 0);
    out.qp = target_qp;
    return true;
}

} // namespace linuxrdp
