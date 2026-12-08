#include "session/session_launcher.hpp"
#include "auth/two_factor.hpp"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <grp.h>
#include <iostream>
#include <pwd.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace linuxrdp {

namespace {

void drop_privileges_if_root(const std::string& username, std::string& out_home) {
    if (geteuid() != 0 || username.empty()) {
        const char* h = std::getenv("HOME");
        if (h) out_home = h;
        return;
    }
    struct passwd* pw = getpwnam(username.c_str());
    if (!pw) {
        return;
    }
    out_home = pw->pw_dir ? pw->pw_dir : "/tmp";
    (void)initgroups(pw->pw_name, pw->pw_gid);
    (void)setgid(pw->pw_gid);
    (void)setuid(pw->pw_uid);
    setenv("USER", pw->pw_name, 1);
    setenv("LOGNAME", pw->pw_name, 1);
    setenv("HOME", out_home.c_str(), 1);
    std::string xdg_rt = "/run/user/" + std::to_string(pw->pw_uid);
    if (std::filesystem::exists(xdg_rt)) {
        setenv("XDG_RUNTIME_DIR", xdg_rt.c_str(), 1);
    } else {
        unsetenv("XDG_RUNTIME_DIR");
    }
    if (chdir(out_home.c_str()) != 0) {
        (void)chdir("/tmp");
    }
}

} // namespace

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
    int32_t height,
    const std::string& username) {

    std::lock_guard<std::mutex> lock(mutex_);

    // If caller explicitly specified an existing display (e.g. ":10"), attach to it.
    if (!requested_display.empty() && requested_display != "auto") {
        return requested_display;
    }

    std::string key = username.empty() ? "_default" : username;

    // Reuse already-running managed session for this specific user on reconnect.
    auto it = sessions_.find(key);
    if (it != sessions_.end()) {
        if (it->second.x_pid > 0 && kill(it->second.x_pid, 0) == 0 && !it->second.display.empty()) {
            std::cout << "[session] Reattaching user '" << key
                      << "' to existing session " << it->second.display << "\n";
            return it->second.display;
        }
        sessions_.erase(it);
    }

    int d = find_free_display();
    if (d < 0) {
        std::cerr << "[session] No free X11 display numbers available\n";
        return {};
    }

    std::string dpy = ":" + std::to_string(d);
    std::string geom = std::to_string(width) + "x" + std::to_string(height) + "x24";
    std::string xorg_log = "/tmp/linuxrdp-xorg-" + std::to_string(d) + ".log";

    bool use_xorg_dummy =
        std::filesystem::exists("/usr/lib/xorg/modules/drivers/dummy_drv.so") &&
        std::filesystem::exists("/etc/X11/xorg-linuxrdp.conf") &&
        std::filesystem::exists("/usr/lib/xorg/Xorg");

    ManagedSession ms{};
    ms.display = dpy;
    bool x_started = false;

    if (use_xorg_dummy) {
        pid_t pid = fork();
        if (pid == 0) {
            setsid();
            std::string dummy_home;
            drop_privileges_if_root(username, dummy_home);
            execl("/usr/lib/xorg/Xorg", "Xorg", dpy.c_str(),
                  "-config", "xorg-linuxrdp.conf",
                  "-logfile", xorg_log.c_str(),
                  "-nolisten", "tcp",
                  "-ac",
                  "-noreset",
                  nullptr);
            _exit(127);
        }
        if (pid > 0) {
            ms.x_pid = pid;
            if (wait_for_x11_socket(d, 3000)) {
                x_started = true;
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
                kill(ms.x_pid, SIGTERM);
                waitpid(ms.x_pid, nullptr, 0);
                ms.x_pid = -1;
            }
        }
    }

    if (!x_started) {
        pid_t pid = fork();
        if (pid == 0) {
            setsid();
            std::string dummy_home;
            drop_privileges_if_root(username, dummy_home);
            execlp("Xvfb", "Xvfb", dpy.c_str(),
                   "-screen", "0", geom.c_str(),
                   "+extension", "RANDR",
                   "+extension", "DAMAGE",
                   "+extension", "XTEST",
                   "-nolisten", "tcp",
                   "-ac",
                   nullptr);
            _exit(127);
        }
        if (pid < 0) {
            std::cerr << "[session] Failed to fork Xvfb\n";
            return {};
        }
        ms.x_pid = pid;

        if (!wait_for_x11_socket(d, 4000)) {
            std::cerr << "[session] Timed out waiting for Xvfb on " << dpy << "\n";
            kill(ms.x_pid, SIGTERM);
            waitpid(ms.x_pid, nullptr, 0);
            return {};
        }
    }

    pid_t spid = fork();
    if (spid == 0) {
        setsid();
        std::string user_home;
        drop_privileges_if_root(username, user_home);

        std::string cmd = session_cmd;
        if (cmd.empty() || cmd == "auto") {
            if (!user_home.empty() && std::filesystem::exists(user_home + "/.xsession")) {
                cmd = user_home + "/.xsession";
            } else {
                cmd = "/etc/X11/Xsession";
            }
        }

        // If user has 2FA enabled, run the in-session 2FA gate before starting the desktop.
        bool needs_2fa = false;
        if (!username.empty()) {
            auto tfa = load_user_2fa(username);
            needs_2fa = tfa.enabled && !tfa.factors.empty();
        }

        setenv("DISPLAY", dpy.c_str(), 1);
        setenv("XDG_SESSION_TYPE", "x11", 1);

        std::string launch_cmd = cmd;
        if (needs_2fa && std::filesystem::exists("/usr/local/bin/btrdp-2fa-gate")) {
            launch_cmd = "/usr/local/bin/btrdp-2fa-gate && exec " + cmd;
        }

        if (std::filesystem::exists("/usr/bin/dbus-run-session")) {
            execlp("dbus-run-session", "dbus-run-session", "--", "/bin/sh", "-c", launch_cmd.c_str(), nullptr);
        }
        execlp("/bin/sh", "/bin/sh", "-c", launch_cmd.c_str(), nullptr);
        _exit(127);
    }
    ms.session_pid = spid;
    sessions_[key] = ms;

    std::cout << "[session] Started isolated X11 session for user '" << key
              << "' on " << dpy << " (" << geom << ")\n";
    return dpy;
}

void SessionLauncher::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [key, ms] : sessions_) {
        if (ms.session_pid > 0) {
            kill(-ms.session_pid, SIGTERM);
            waitpid(ms.session_pid, nullptr, WNOHANG);
        }
        if (ms.x_pid > 0) {
            kill(ms.x_pid, SIGTERM);
            waitpid(ms.x_pid, nullptr, WNOHANG);
        }
    }
    sessions_.clear();
}

} // namespace linuxrdp
