#include "pipeline/activity_classifier.hpp"

#include <algorithm>

namespace linuxrdp {

ActivityClassifier::ActivityClassifier(ClassifierConfig config)
    : cfg_(config), last_high_motion_(std::chrono::steady_clock::now()) {}

void ActivityClassifier::on_frame_ack(uint32_t inflight_frames, double rtt_ms) {
    inflight_frames_ = inflight_frames;
    smoothed_rtt_ms_ = 0.8 * smoothed_rtt_ms_ + 0.2 * rtt_ms;
}

StreamDecision ActivityClassifier::on_frame(
    int32_t screen_width,
    int32_t screen_height,
    const std::vector<Rect>& dirty_rects,
    std::chrono::steady_clock::time_point now) {

    StreamDecision decision{};
    const int64_t screen_area =
        std::max<int64_t>(1, static_cast<int64_t>(screen_width) * screen_height);

    int64_t dirty_area = 0;
    for (const auto& r : dirty_rects) {
        dirty_area += r.area();
    }
    decision.dirty_ratio = std::min(1.0, static_cast<double>(dirty_area) / screen_area);

    const StreamMode prev_mode = mode_;
    const bool high_motion = decision.dirty_ratio >= cfg_.streaming_dirty_threshold;

    if (high_motion) {
        consecutive_high_motion_++;
        last_high_motion_ = now;
        if (mode_ != StreamMode::STREAMING_FLUID &&
            consecutive_high_motion_ >= cfg_.streaming_enter_frames) {
            mode_ = StreamMode::STREAMING_FLUID;
            needs_reconstruction_ = true;
            decision.force_keyframe = true;
        }
    } else {
        consecutive_high_motion_ = 0;
        if (mode_ == StreamMode::STREAMING_FLUID) {
            auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  now - last_high_motion_)
                                  .count();
            if (elapsed_ms >= cfg_.settle_ms_for_reconstruct) {
                mode_ = StreamMode::RECONSTRUCTING;
                decision.trigger_reconstruction = true;
                needs_reconstruction_ = false;
            }
        } else if (mode_ == StreamMode::RECONSTRUCTING) {
            mode_ = StreamMode::STATIC_CRISP;
        }
    }

    decision.mode = mode_;
    decision.mode_changed = (mode_ != prev_mode);

    // Adaptive fluidity & congestion control based on client FrameAcknowledge feedback.
    int32_t fps = cfg_.max_fps;
    int32_t qp = 24;

    if (mode_ == StreamMode::STREAMING_FLUID) {
        // Favor fluidity on full-window activity; adapt QP if client queue builds up.
        if (inflight_frames_ >= static_cast<uint32_t>(cfg_.max_inflight_frames)) {
            fps = std::max(cfg_.min_fps, cfg_.max_fps / 2);
            qp = 30;
        } else if (smoothed_rtt_ms_ > 40.0) {
            fps = std::min(cfg_.max_fps, 30);
            qp = 27;
        } else {
            fps = cfg_.max_fps;
            qp = 23;
        }
    } else {
        fps = 30;
        qp = 18;
    }

    decision.target_fps = fps;
    decision.target_qp = qp;
    return decision;
}

bool ActivityClassifier::should_reconstruct_idle(std::chrono::steady_clock::time_point now) {
    if (!needs_reconstruction_ || mode_ != StreamMode::STREAMING_FLUID) {
        return false;
    }
    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          now - last_high_motion_)
                          .count();
    if (elapsed_ms >= cfg_.settle_ms_for_reconstruct) {
        mode_ = StreamMode::RECONSTRUCTING;
        needs_reconstruction_ = false;
        return true;
    }
    return false;
}

} // namespace linuxrdp
