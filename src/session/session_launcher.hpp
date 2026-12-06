#pragma once

#include <cstdint>
#include <string>
#include <sys/types.h>

namespace linuxrdp {

class SessionLauncher {
public:
    SessionLauncher() = default;
    ~SessionLauncher();

    SessionLauncher(const SessionLauncher&) = delete;
    SessionLauncher& operator=(const SessionLauncher&) = delete;

    // Ensures a usable X11 display exists.
    // If requested_display is "auto", spawns a managed Xvfb + desktop session.
    // Returns the active X11 display string (e.g. ":20"), or empty on failure.
    std::string ensure_session(
        const std::string& requested_display,
        const std::string& session_cmd,
        int32_t width,
        int32_t height);

    void shutdown();

private:
    int find_free_display() const;
    bool wait_for_x11_socket(int display_num, int timeout_ms) const;

    std::string active_display_;
    pid_t xvfb_pid_ = -1;
    pid_t session_pid_ = -1;
};

} // namespace linuxrdp
