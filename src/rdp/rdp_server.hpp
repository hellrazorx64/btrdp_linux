#pragma once

#include "common/config.hpp"
#include "session/session_launcher.hpp"

#include <atomic>
#include <cstdint>
#include <string>

namespace linuxrdp {

using ServerConfig = AppConfig;

class RdpServer {
public:
    RdpServer(ServerConfig config, SessionLauncher* launcher);
    ~RdpServer();

    bool run();
    void stop();

private:
    ServerConfig config_;
    SessionLauncher* launcher_ = nullptr;
    std::atomic<bool> running_{false};
};

} // namespace linuxrdp
