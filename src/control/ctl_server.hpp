#pragma once

#include <atomic>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace linuxrdp {

// Local Unix domain control socket (/run/linuxrdp/ctl.sock) using kernel SO_PEERCRED
// so non-sudo users can safely manage their own 2FA & RDP password without sudo.
class ControlServer {
public:
    explicit ControlServer(std::string sam_file = "/etc/linuxrdp/sam");
    ~ControlServer();

    bool start(const std::string& socket_path = "/run/linuxrdp/ctl.sock");
    void stop();

    // Tracks the latest remote IP for a user so 2FA audit entries include their IP.
    static void set_user_ip(const std::string& user, const std::string& ip);
    static std::string get_user_ip(const std::string& user);

private:
    void accept_loop();
    std::string handle_command(const std::string& caller_user, bool is_root, const std::string& line);

    std::string sam_file_;
    std::string socket_path_;
    int listen_fd_ = -1;
    std::atomic<bool> running_{false};
    std::thread thread_;
    std::mutex trust_mutex_;
    std::unordered_map<std::string, std::time_t> trusted_until_;
    std::unordered_map<std::string, int> failed_2fa_count_;
    std::unordered_map<std::string, std::time_t> locked_until_;
};

} // namespace linuxrdp
