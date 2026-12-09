#include "common/config.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>

namespace linuxrdp {

namespace {
std::string trim(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}
} // namespace

bool load_config_file(const std::string& path, AppConfig& cfg) {
    std::ifstream in(path);
    if (!in.is_open()) {
        return false;
    }

    std::string line;
    while (std::getline(in, line)) {
        auto hash = line.find('#');
        if (hash != std::string::npos) line.resize(hash);
        auto semi = line.find(';');
        if (semi != std::string::npos) line.resize(semi);

        auto eq = line.find('=');
        if (eq == std::string::npos) continue;

        std::string key = trim(line.substr(0, eq));
        std::string val = trim(line.substr(eq + 1));
        if (key.empty() || val.empty()) continue;

        if (key == "bind") cfg.bind_address = val;
        else if (key == "port") cfg.port = static_cast<uint16_t>(std::atoi(val.c_str()));
        else if (key == "display") cfg.display = val;
        else if (key == "session") cfg.session_cmd = val;
        else if (key == "width") cfg.initial_width = std::atoi(val.c_str());
        else if (key == "height") cfg.initial_height = std::atoi(val.c_str());
        else if (key == "cert") cfg.cert_file = val;
        else if (key == "key") cfg.key_file = val;
        else if (key == "nla_sam_file") cfg.nla_sam_file = val;
        else if (key == "tls_min_version") cfg.tls_min_version = val;
        else if (key == "max_fps") cfg.max_fps = std::atoi(val.c_str());
        else if (key == "max_bitrate_kbps") cfg.max_bitrate_kbps = std::atoi(val.c_str());
        else if (key == "graphics_mode") cfg.graphics_mode = val;
        else if (key == "streaming_threshold") cfg.streaming_threshold = std::atof(val.c_str());
        else if (key == "reconstruct_ms") cfg.reconstruct_ms = std::atoi(val.c_str());
        else if (key == "require_auth") cfg.require_auth = (val == "true" || val == "1" || val == "yes");
    }

    std::cout << "[config] Loaded " << path << "\n";
    return true;
}

} // namespace linuxrdp
