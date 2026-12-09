#pragma once

#include <cstdint>
#include <string>

namespace linuxrdp {

struct AppConfig {
    std::string bind_address = "0.0.0.0";
    uint16_t port = 3390;

    // "auto" spawns a managed virtual X11 display; or pass ":10" to attach to an existing one.
    std::string display = "auto";

    // "auto" runs ~/.xsession or /etc/X11/Xsession; or set e.g. "xfce4-session", "startplasma-x11".
    std::string session_cmd = "auto";

    int32_t initial_width = 1920;
    int32_t initial_height = 1080;

    std::string cert_file = "certs/server.crt";
    std::string key_file = "certs/server.key";
    std::string nla_sam_file = "/etc/linuxrdp/sam";
    std::string tls_min_version = "1.3"; // "1.3" (strict) or "1.2" (compatibility mode)

    int32_t max_fps = 60;
    int32_t max_bitrate_kbps = 3000; // Per-monitor VBV cap for low upload speeds
    std::string graphics_mode = "compat"; // "compat" (low-bandwidth) or "super" (high profile + sliced threads)
    double streaming_threshold = 0.25;
    int32_t reconstruct_ms = 350;
    bool require_auth = false;
};

// Loads key=value pairs from an INI/conf file (missing file is non-fatal).
bool load_config_file(const std::string& path, AppConfig& cfg);

} // namespace linuxrdp
