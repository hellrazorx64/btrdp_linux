#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <unordered_map>

namespace linuxrdp {

class SessionLauncher {
public:
    SessionLauncher() = default;
    ~SessionLauncher();

    SessionLauncher(const SessionLauncher&) = delete;
    SessionLauncher& operator=(const SessionLauncher&) = delete;

    // Ensures a usable X11 display exists for the given user.
    // If requested_display is "auto", spawns (or reuses) a per-user Xorg/Xvfb + desktop session.
    std::string ensure_session(
        const std::string& requested_display,
        const std::string& session_cmd,
        int32_t width,
        int32_t height,
        const std::string& username = "");

    void shutdown();

private:
    struct ManagedSession {
        std::string display;
        pid_t x_pid = -1;
        pid_t session_pid = -1;
    };

    int find_free_display() const;
    bool wait_for_x11_socket(int display_num, int timeout_ms) const;

    std::mutex mutex_;
    std::unordered_map<std::string, ManagedSession> sessions_;
};

} // namespace linuxrdp
