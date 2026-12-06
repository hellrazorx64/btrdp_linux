#pragma once

#include "common/types.hpp"

#include <X11/Xlib.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#include <string>

namespace linuxrdp {

class X11Capture {
public:
    X11Capture() = default;
    ~X11Capture();

    X11Capture(const X11Capture&) = delete;
    X11Capture& operator=(const X11Capture&) = delete;

    bool init(const std::string& display_name);
    bool reinit();
    void shutdown();

    // Captures dirty regions (or full frame if force_full is true).
    // Returns false if no pixels changed and force_full is false.
    bool capture(CapturedFrame& out_frame, bool force_full = false);

    int32_t width() const { return width_; }
    int32_t height() const { return height_; }
    Display* display() const { return display_; }

private:
    Display* display_ = nullptr;
    std::string display_name_;
    Window root_ = 0;
    int screen_ = 0;
    int32_t width_ = 0;
    int32_t height_ = 0;

    XImage* shm_image_ = nullptr;
    XShmSegmentInfo shm_info_{};
    bool shm_attached_ = false;

    Damage damage_ = 0;
    int damage_event_base_ = 0;
    bool first_frame_ = true;
    std::vector<uint8_t> prev_frame_;
};

} // namespace linuxrdp
