#include "capture/x11_capture.hpp"

#include <X11/Xutil.h>
#include <algorithm>
#include <cstring>
#include <iostream>
#include <sys/ipc.h>
#include <sys/shm.h>

namespace linuxrdp {

X11Capture::~X11Capture() {
    shutdown();
}

bool X11Capture::init(const std::string& display_name) {
    display_name_ = display_name;
    const char* name = display_name_.empty() ? nullptr : display_name_.c_str();
    display_ = XOpenDisplay(name);
    if (!display_) {
        std::cerr << "[capture] Failed to open X11 display: "
                  << (name ? name : "(default)") << "\n";
        return false;
    }

    screen_ = DefaultScreen(display_);
    root_ = RootWindow(display_, screen_);

    XWindowAttributes attrs{};
    XGetWindowAttributes(display_, root_, &attrs);
    width_ = attrs.width;
    height_ = attrs.height;

    if (!XShmQueryExtension(display_)) {
        std::cerr << "[capture] XShm extension not available\n";
        shutdown();
        return false;
    }

    int damage_error_base = 0;
    if (!XDamageQueryExtension(display_, &damage_event_base_, &damage_error_base)) {
        std::cerr << "[capture] XDamage extension not available\n";
        shutdown();
        return false;
    }

    shm_image_ = XShmCreateImage(
        display_,
        DefaultVisual(display_, screen_),
        static_cast<unsigned int>(DefaultDepth(display_, screen_)),
        ZPixmap,
        nullptr,
        &shm_info_,
        static_cast<unsigned int>(width_),
        static_cast<unsigned int>(height_));

    if (!shm_image_) {
        std::cerr << "[capture] XShmCreateImage failed\n";
        shutdown();
        return false;
    }

    const size_t buf_size = static_cast<size_t>(shm_image_->bytes_per_line) *
                            static_cast<size_t>(shm_image_->height);
    shm_info_.shmid = shmget(IPC_PRIVATE, buf_size, IPC_CREAT | 0666);
    if (shm_info_.shmid < 0) {
        std::cerr << "[capture] shmget failed\n";
        shutdown();
        return false;
    }

    shm_info_.shmaddr = shm_image_->data = static_cast<char*>(shmat(shm_info_.shmid, nullptr, 0));
    if (shm_info_.shmaddr == reinterpret_cast<char*>(-1)) {
        std::cerr << "[capture] shmat failed\n";
        shm_info_.shmaddr = nullptr;
        shutdown();
        return false;
    }

    shm_info_.readOnly = False;
    if (!XShmAttach(display_, &shm_info_)) {
        std::cerr << "[capture] XShmAttach failed\n";
        shutdown();
        return false;
    }
    shm_attached_ = true;
    shmctl(shm_info_.shmid, IPC_RMID, nullptr);

    damage_ = XDamageCreate(display_, root_, XDamageReportNonEmpty);
    XSync(display_, False);
    first_frame_ = true;
    prev_frame_.assign(buf_size, 0);

    std::cout << "[capture] Initialized X11 SHM+Damage capture: "
              << width_ << "x" << height_ << "\n";
    return true;
}

bool X11Capture::reinit() {
    std::string saved = display_name_;
    shutdown();
    return init(saved);
}

void X11Capture::shutdown() {
    if (display_) {
        if (damage_) {
            XDamageDestroy(display_, damage_);
            damage_ = 0;
        }
        if (shm_attached_) {
            XShmDetach(display_, &shm_info_);
            shm_attached_ = false;
        }
        if (shm_info_.shmaddr) {
            shmdt(shm_info_.shmaddr);
            shm_info_.shmaddr = nullptr;
        }
        if (shm_image_) {
            shm_image_->data = nullptr;
            XDestroyImage(shm_image_);
            shm_image_ = nullptr;
        }
        XCloseDisplay(display_);
        display_ = nullptr;
    }
}

bool X11Capture::capture(CapturedFrame& out_frame, bool force_full) {
    if (!display_ || !shm_image_) {
        return false;
    }

    out_frame.dirty_rects.clear();
    out_frame.full_frame = false;

    bool has_damage = false;
    while (XPending(display_) > 0) {
        XEvent ev{};
        XNextEvent(display_, &ev);
        if (ev.type == damage_event_base_ + XDamageNotify) {
            has_damage = true;
        }
    }

    if (first_frame_ || force_full) {
        first_frame_ = false;
        out_frame.full_frame = true;
        out_frame.dirty_rects.push_back({0, 0, width_, height_});
        if (has_damage) {
            XDamageSubtract(display_, damage_, None, None);
            XFlush(display_);
        }
    } else if (has_damage) {
        XserverRegion region = XFixesCreateRegion(display_, nullptr, 0);
        XDamageSubtract(display_, damage_, None, region);
        XFlush(display_);

        int num_rects = 0;
        XRectangle* rects = XFixesFetchRegion(display_, region, &num_rects);
        if (rects && num_rects > 0) {
            out_frame.dirty_rects.reserve(static_cast<size_t>(num_rects));
            for (int i = 0; i < num_rects; ++i) {
                int32_t x = std::max<int32_t>(0, rects[i].x);
                int32_t y = std::max<int32_t>(0, rects[i].y);
                int32_t w = std::min<int32_t>(width_ - x, rects[i].width);
                int32_t h = std::min<int32_t>(height_ - y, rects[i].height);
                if (w > 0 && h > 0) {
                    out_frame.dirty_rects.push_back({x, y, w, h});
                }
            }
        }
        if (rects) {
            XFree(rects);
        }
        XFixesDestroyRegion(display_, region);
    }

    if (!XShmGetImage(display_, root_, shm_image_, 0, 0, AllPlanes)) {
        return false;
    }

    const auto* curr = reinterpret_cast<const uint8_t*>(shm_image_->data);
    const size_t buf_size = static_cast<size_t>(shm_image_->bytes_per_line) * height_;

    // If XDamage didn't report rects (e.g. virtual Xorg drivers like xorgxrdp),
    // detect changed 64x64 tiles directly against the previous frame.
    if (out_frame.dirty_rects.empty()) {
        constexpr int32_t kTile = 64;
        for (int32_t ty = 0; ty < height_; ty += kTile) {
            int32_t th = std::min(kTile, height_ - ty);
            for (int32_t tx = 0; tx < width_; tx += kTile) {
                int32_t tw = std::min(kTile, width_ - tx);
                bool changed = false;
                for (int32_t row = 0; row < th; row += 2) {
                    size_t off = static_cast<size_t>(ty + row) * shm_image_->bytes_per_line +
                                 static_cast<size_t>(tx) * 4;
                    if (std::memcmp(curr + off, prev_frame_.data() + off, static_cast<size_t>(tw) * 4) != 0) {
                        changed = true;
                        break;
                    }
                }
                if (changed) {
                    out_frame.dirty_rects.push_back({tx, ty, tw, th});
                }
            }
        }
        if (out_frame.dirty_rects.empty()) {
            return false;
        }
    }

    std::memcpy(prev_frame_.data(), curr, buf_size);

    out_frame.bgra_data = curr;
    out_frame.width = width_;
    out_frame.height = height_;
    out_frame.stride = shm_image_->bytes_per_line;
    return true;
}

} // namespace linuxrdp
