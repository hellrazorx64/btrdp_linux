#pragma once

#include "common/types.hpp"

#include <chrono>
#include <cstdint>
#include <deque>

namespace linuxrdp {

enum class StreamMode {
    STATIC_CRISP,     // Sharp text/UI: lossless/RFX/uncompressed dirty tiles
    STREAMING_FLUID,  // High-motion / full-window: H.264 AVC420 low-latency
    RECONSTRUCTING    // Post-motion settle: crisp refinement pass
};

struct StreamDecision {
    StreamMode mode = StreamMode::STATIC_CRISP;
    int32_t target_fps = 30;
    int32_t target_qp = 24;          // Lower = sharper, higher = faster/smaller
    bool force_keyframe = false;
    bool trigger_reconstruction = false;
    bool mode_changed = false;
    double dirty_ratio = 0.0;
};

struct ClassifierConfig {
    double streaming_dirty_threshold = 0.25;  // >= 25% of screen changing
    int32_t streaming_enter_frames = 4;       // consecutive high-motion frames to enter streaming
    int32_t settle_ms_for_reconstruct = 350;  // quiet period before crisp reconstruction
    int32_t max_fps = 60;
    int32_t min_fps = 15;
    int32_t max_inflight_frames = 3;          // backpressure limit from FrameAcknowledge
};

class ActivityClassifier {
public:
    explicit ActivityClassifier(ClassifierConfig config = {});

    // Called each time a frame with dirty rects is captured.
    StreamDecision on_frame(
        int32_t screen_width,
        int32_t screen_height,
        const std::vector<Rect>& dirty_rects,
        std::chrono::steady_clock::time_point now);

    // Called periodically when no damage occurred, to check if we should reconstruct.
    bool should_reconstruct_idle(std::chrono::steady_clock::time_point now);

    // Called when MS-RDPEGFX FrameAcknowledge arrives from the Windows RDP client.
    void on_frame_ack(uint32_t inflight_frames, double rtt_ms);

    StreamMode current_mode() const { return mode_; }

private:
    ClassifierConfig cfg_;
    StreamMode mode_ = StreamMode::STATIC_CRISP;
    int32_t consecutive_high_motion_ = 0;
    bool needs_reconstruction_ = false;
    std::chrono::steady_clock::time_point last_high_motion_{};
    uint32_t inflight_frames_ = 0;
    double smoothed_rtt_ms_ = 10.0;
};

} // namespace linuxrdp
