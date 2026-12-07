#include "session/session_launcher.hpp"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace linuxrdp {

SessionLauncher::~SessionLauncher() {
    shutdown();
}

int SessionLauncher::find_free_display() const {
    for (int d = 20; d < 100; ++d) {
        std::string sock = "/tmp/.X11-unix/X" + std::to_string(d);
        std::string lock = "/tmp/.X" + std::to_string(d) + "-lock";
        if (!std::filesystem::exists(sock) && !std::filesystem::exists(lock)) {
            return d;
        }
    }
    return -1;
}

bool SessionLauncher::wait_for_x11_socket(int display_num, int timeout_ms) const {
    std::string sock = "/tmp/.X11-unix/X" + std::to_string(display_num);
    int waited = 0;
    while (waited < timeout_ms) {
        if (std::filesystem::exists(sock)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        waited += 50;
    }
    return false;
}

std::string SessionLauncher::ensure_session(
    const std::string& requested_display,
    const std::string& session_cmd,
    int32_t width,
    int32_t height) {

    // If caller explicitly specified an existing display (e.g. ":10"), attach to it.
    if (!requested_display.empty() && requested_display != "auto") {
        active_display_ = requested_display;
        return active_display_;
    }

    // Reuse already-running managed session on reconnect.
    if (xvfb_pid_ > 0 && kill(xvfb_pid_, 0) == 0 && !active_display_.empty()) {
        return active_display_;
    }

    int d = find_free_display();
    if (d < 0) {
        std::cerr << "[session] No free X11 display numbers available\n";
        return {};
    }

    std::string dpy = ":" + std::to_string(d);
    std::string geom = std::to_string(width) + "x" + std::to_string(height) + "x24";

    // Prefer Xorg + dummy driver (using /etc/X11/xorg-linuxrdp.conf so non-root Xorg allows it);
    // automatically fall back to Xvfb if Xorg fails to start.
    bool use_xorg_dummy =
        std::filesystem::exists("/usr/lib/xorg/modules/drivers/dummy_drv.so") &&
        std::filesystem::exists("/etc/X11/xorg-linuxrdp.conf") &&
        std::filesystem::exists("/usr/lib/xorg/Xorg");

    std::string xorg_log = "/tmp/linuxrdp-xorg-" + std::to_string(d) + ".log";
    bool x_started = false;

    if (use_xorg_dummy) {
        pid_t pid = fork();
        if (pid == 0) {
            setsid();
            execl("/usr/lib/xorg/Xorg", "Xorg", dpy.c_str(),
                  "-config", "xorg-linuxrdp.conf",
                  "-logfile", xorg_log.c_str(),
                  "-nolisten", "tcp",
                  "-noreset",
                  nullptr);
            _exit(127);
        }
        if (pid > 0) {
            xvfb_pid_ = pid;
            if (wait_for_x11_socket(d, 3000)) {
                x_started = true;
                // Add and activate an exact WxH mode on Xorg's dummy output so all monitors fit.
                std::string mode_cmd =
                    "DISPLAY=" + dpy + " sh -c '"
                    "OUT=$(xrandr | awk \"/ connected/{print \\$1; exit}\"); "
                    "ML=$(cvt " + std::to_string(width) + " " + std::to_string(height) + " 60 | awk \"/Modeline/{sub(/^.*Modeline \\\"[^\\\"]+\\\" /,\\\"\\\"); print}\"); "
                    "xrandr --newmode rdp $ML 2>/dev/null || true; "
                    "xrandr --addmode \"$OUT\" rdp 2>/dev/null || true; "
                    "xrandr --output \"$OUT\" --mode rdp 2>/dev/null || xrandr --fb " +
                    std::to_string(width) + "x" + std::to_string(height) + " 2>/dev/null || true'";
                (void)std::system(mode_cmd.c_str());
            } else {
                std::cerr << "[session] Xorg dummy failed to start (see " << xorg_log
                          << "), falling back to Xvfb\n";
                kill(xvfb_pid_, SIGTERM);
                waitpid(xvfb_pid_, nullptr, 0);
                xvfb_pid_ = -1;
            }
        }
    }

    if (!x_started) {
        pid_t pid = fork();
        if (pid == 0) {
            setsid();
            execlp("Xvfb", "Xvfb", dpy.c_str(),
                   "-screen", "0", geom.c_str(),
                   "+extension", "RANDR",
                   "+extension", "DAMAGE",
                   "+extension", "XTEST",
                   "-nolisten", "tcp",
                   nullptr);
            _exit(127);
        }
        if (pid < 0) {
            std::cerr << "[session] Failed to fork Xvfb\n";
            return {};
        }
        xvfb_pid_ = pid;

        if (!wait_for_x11_socket(d, 4000)) {
            std::cerr << "[session] Timed out waiting for Xvfb on " << dpy << "\n";
            shutdown();
            return {};
        }
    }

    // Determine desktop-agnostic session command.
    std::string cmd = session_cmd;
    if (cmd.empty() || cmd == "auto") {
        const char* home = std::getenv("HOME");
        if (home && std::filesystem::exists(std::string(home) + "/.xsession")) {
            cmd = std::string(home) + "/.xsession";
        } else {
            cmd = "/etc/X11/Xsession";
        }
    }

    pid_t spid = fork();
    if (spid == 0) {
        setsid();
        setenv("DISPLAY", dpy.c_str(), 1);
        setenv("XDG_SESSION_TYPE", "x11", 1);
        if (std::filesystem::exists("/usr/bin/dbus-run-session")) {
            execlp("dbus-run-session", "dbus-run-session", "--", "/bin/sh", "-c", cmd.c_str(), nullptr);
        }
        execlp("/bin/sh", "/bin/sh", "-c", cmd.c_str(), nullptr);
        _exit(127);
    }
    session_pid_ = spid;
    active_display_ = dpy;

    std::cout << "[session] Started managed X11 session on " << dpy
              << " (" << geom << ") using: " << cmd << "\n";
    return active_display_;
}

void SessionLauncher::shutdown() {
    if (session_pid_ > 0) {
        kill(-session_pid_, SIGTERM);
        waitpid(session_pid_, nullptr, WNOHANG);
        session_pid_ = -1;
    }
    if (xvfb_pid_ > 0) {
        kill(xvfb_pid_, SIGTERM);
        waitpid(xvfb_pid_, nullptr, WNOHANG);
        xvfb_pid_ = -1;
    }
    active_display_.clear();
}

} // namespace linuxrdp
