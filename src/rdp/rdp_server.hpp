#pragma once

#include "common/config.hpp"

#include <atomic>
#include <cstdint>
#include <string>

namespace linuxrdp {

using ServerConfig = AppConfig;

class RdpServer {
public:
    explicit RdpServer(ServerConfig config);
    ~RdpServer();

    bool run();
    void stop();

private:
    ServerConfig config_;
    std::atomic<bool> running_{false};
};

} // namespace linuxrdp
