#include "control/ctl_server.hpp"

#include "auth/two_factor.hpp"
#include "common/audit_log.hpp"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <pwd.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace linuxrdp {

namespace {
std::mutex g_ip_mutex;
std::unordered_map<std::string, std::string> g_user_ips;
} // namespace

void ControlServer::set_user_ip(const std::string& user, const std::string& ip) {
    if (user.empty()) return;
    std::lock_guard<std::mutex> lock(g_ip_mutex);
    g_user_ips[user] = ip;
}

std::string ControlServer::get_user_ip(const std::string& user) {
    std::lock_guard<std::mutex> lock(g_ip_mutex);
    auto it = g_user_ips.find(user);
    return (it != g_user_ips.end()) ? it->second : "-";
}

ControlServer::ControlServer(std::string sam_file) : sam_file_(std::move(sam_file)) {}

ControlServer::~ControlServer() {
    stop();
}

bool ControlServer::start(const std::string& socket_path) {
    socket_path_ = socket_path;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(socket_path_).parent_path(), ec);
    unlink(socket_path_.c_str());

    listen_fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
        std::cerr << "[ctl] Failed to create Unix socket\n";
        return false;
    }

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, socket_path_.c_str(), sizeof(addr.sun_path) - 1);

    if (bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "[ctl] Failed to bind " << socket_path_ << "\n";
        close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    chmod(socket_path_.c_str(), 0666);

    if (listen(listen_fd_, 16) < 0) {
        std::cerr << "[ctl] Failed to listen on " << socket_path_ << "\n";
        close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    running_ = true;
    thread_ = std::thread(&ControlServer::accept_loop, this);
    std::cout << "[ctl] Control socket listening on " << socket_path_ << " (SO_PEERCRED)\n";
    return true;
}

void ControlServer::stop() {
    running_ = false;
    if (listen_fd_ >= 0) {
        shutdown(listen_fd_, SHUT_RDWR);
        close(listen_fd_);
        listen_fd_ = -1;
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    if (!socket_path_.empty()) {
        unlink(socket_path_.c_str());
    }
}

void ControlServer::accept_loop() {
    while (running_) {
        int fd = accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) {
            if (!running_) break;
            continue;
        }

        struct ucred cred{};
        socklen_t len = sizeof(cred);
        std::string caller_user;
        bool is_root = false;
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0) {
            is_root = (cred.uid == 0);
            struct passwd* pw = getpwuid(cred.uid);
            if (pw && pw->pw_name) {
                caller_user = pw->pw_name;
            }
        }

        char buf[2048]{};
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        if (n > 0) {
            std::string line(buf, static_cast<size_t>(n));
            while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
                line.pop_back();
            }
            std::string reply = handle_command(caller_user, is_root, line);
            if (reply.empty() || reply.back() != '\n') reply.push_back('\n');
            (void)write(fd, reply.data(), reply.size());
        }
        close(fd);
    }
}

std::string ControlServer::handle_command(
    const std::string& caller_user, bool is_root, const std::string& line) {

    if (caller_user.empty()) {
        return "ERR unknown caller UID";
    }

    std::istringstream iss(line);
    std::string cmd;
    iss >> cmd;

    // Optional --user <target> (only honored if caller is root).
    auto resolve_target = [&](const std::string& requested) -> std::string {
        if (requested.empty()) return caller_user;
        if (is_root || requested == caller_user) return requested;
        return {};
    };

    if (cmd == "2FA_LIST") {
        std::string req_user;
        iss >> req_user;
        std::string target = resolve_target(req_user);
        if (target.empty()) return "ERR permission denied";

        auto cfg = load_user_2fa(target);
        std::ostringstream oss;
        oss << "OK status=" << (cfg.enabled ? "enabled" : "disabled") << "\n";
        if (cfg.factors.empty()) {
            oss << "(no 2FA methods enrolled)\n";
        } else {
            for (size_t i = 0; i < cfg.factors.size(); ++i) {
                const auto& f = cfg.factors[i];
                oss << (i + 1) << ". "
                    << (f.type == FactorType::YUBIKEY ? "yubikey" : "totp")
                    << " (" << f.name << ")"
                    << (i == 0 ? " [PRIMARY]" : "") << "\n";
            }
        }
        return oss.str();
    }

    if (cmd == "2FA_GEN_TOTP") {
        return "OK " + generate_totp_secret();
    }

    if (cmd == "2FA_ADD_TOTP") {
        std::string name, secret, code, req_user;
        iss >> name >> secret >> code >> req_user;
        std::string target = resolve_target(req_user);
        if (target.empty()) return "ERR permission denied";
        if (!verify_totp_code(secret, code)) {
            return "ERR invalid 6-digit TOTP code — enrollment aborted";
        }
        auto cfg = load_user_2fa(target);
        cfg.factors.push_back({FactorType::TOTP, name, secret});
        cfg.enabled = true;
        return save_user_2fa(target, cfg) ? "OK TOTP enrolled and 2FA enabled" : "ERR failed to save 2FA config";
    }

    if (cmd == "2FA_ADD_YUBIKEY") {
        std::string name, otp, req_user;
        iss >> name >> otp >> req_user;
        std::string target = resolve_target(req_user);
        if (target.empty()) return "ERR permission denied";
        if (otp.size() < 32) {
            return "ERR invalid YubiKey OTP (touch your YubiKey)";
        }
        std::string pub_id = otp.substr(0, 12);
        auto cfg = load_user_2fa(target);
        cfg.factors.push_back({FactorType::YUBIKEY, name, pub_id});
        cfg.enabled = true;
        return save_user_2fa(target, cfg)
                   ? ("OK YubiKey '" + name + "' (" + pub_id + ") enrolled and 2FA enabled")
                   : "ERR failed to save 2FA config";
    }

    if (cmd == "2FA_SET") {
        std::vector<int> order;
        std::string tok, req_user;
        while (iss >> tok) {
            if (tok == "--user") {
                iss >> req_user;
            } else {
                order.push_back(std::atoi(tok.c_str()));
            }
        }
        std::string target = resolve_target(req_user);
        if (target.empty()) return "ERR permission denied";

        auto cfg = load_user_2fa(target);
        if (cfg.factors.empty()) return "ERR no 2FA methods enrolled";

        std::vector<TwoFactorEntry> reordered;
        std::vector<bool> used(cfg.factors.size(), false);
        for (int idx : order) {
            if (idx >= 1 && static_cast<size_t>(idx) <= cfg.factors.size() && !used[idx - 1]) {
                reordered.push_back(cfg.factors[idx - 1]);
                used[idx - 1] = true;
            }
        }
        for (size_t i = 0; i < cfg.factors.size(); ++i) {
            if (!used[i]) reordered.push_back(cfg.factors[i]);
        }
        cfg.factors = std::move(reordered);
        return save_user_2fa(target, cfg) ? "OK 2FA priority updated" : "ERR failed to save";
    }

    if (cmd == "2FA_DISABLE" || cmd == "2FA_ENABLE") {
        std::string req_user;
        iss >> req_user;
        std::string target = resolve_target(req_user);
        if (target.empty()) return "ERR permission denied";
        auto cfg = load_user_2fa(target);
        cfg.enabled = (cmd == "2FA_ENABLE");
        return save_user_2fa(target, cfg)
                   ? (std::string("OK 2FA ") + (cfg.enabled ? "enabled" : "disabled") + " for " + target)
                   : "ERR failed to save";
    }

    if (cmd == "2FA_VERIFY") {
        std::string code;
        int idx = -1;
        iss >> code >> idx;
        std::string ip = get_user_ip(caller_user);
        std::time_t now = std::time(nullptr);

        {
            std::lock_guard<std::mutex> lock(trust_mutex_);
            auto lit = locked_until_.find(caller_user);
            if (lit != locked_until_.end() && now < lit->second) {
                long rem = static_cast<long>(lit->second - now);
                audit_log("2FA_LOCKED_ATTEMPT", ip, caller_user, "remaining_sec=" + std::to_string(rem));
                return "ERR locked " + std::to_string(rem);
            }
        }

        auto cfg = load_user_2fa(caller_user);
        if (verify_user_2fa(cfg, code, idx)) {
            {
                std::lock_guard<std::mutex> lock(trust_mutex_);
                failed_2fa_count_.erase(caller_user);
                locked_until_.erase(caller_user);
            }
            audit_log("2FA_OK", ip, caller_user);
            return "OK";
        }

        int fails = 0;
        {
            std::lock_guard<std::mutex> lock(trust_mutex_);
            fails = ++failed_2fa_count_[caller_user];
            if (fails >= 3) {
                locked_until_[caller_user] = now + 300; // 5-minute penalty
                failed_2fa_count_[caller_user] = 0;
                audit_log("2FA_LOCKOUT", ip, caller_user, "attempts=3/3 penalty_sec=300");
                return "ERR locked 300";
            }
        }
        audit_log("2FA_FAIL", ip, caller_user, "attempts=" + std::to_string(fails) + "/3");
        return "ERR invalid " + std::to_string(3 - fails);
    }

    if (cmd == "2FA_TRUST") {
        int seconds = 28800;
        iss >> seconds;
        if (seconds < 60) seconds = 60;
        if (seconds > 86400) seconds = 86400;
        std::lock_guard<std::mutex> lock(trust_mutex_);
        trusted_until_[caller_user] = std::time(nullptr) + seconds;
        return "OK trusted";
    }

    if (cmd == "2FA_IS_TRUSTED") {
        std::lock_guard<std::mutex> lock(trust_mutex_);
        auto it = trusted_until_.find(caller_user);
        if (it != trusted_until_.end() && std::time(nullptr) < it->second) {
            return "OK trusted";
        }
        return "NO";
    }

    if (cmd == "2FA_UNTRUST") {
        std::lock_guard<std::mutex> lock(trust_mutex_);
        trusted_until_.erase(caller_user);
        audit_log("SESSION_LOCK", get_user_ip(caller_user), caller_user);
        return "OK locked";
    }

    if (cmd == "SET_PASSWORD") {
        std::string sam_line, req_user;
        iss >> sam_line >> req_user;
        auto colon = sam_line.find(':');
        if (colon == std::string::npos) return "ERR invalid SAM line";
        std::string sam_user = sam_line.substr(0, colon);
        std::string target = resolve_target(req_user.empty() ? sam_user : req_user);
        if (target.empty() || target != sam_user) return "ERR permission denied";

        std::vector<std::string> lines;
        {
            std::ifstream in(sam_file_);
            std::string l;
            while (std::getline(in, l)) {
                if (l.rfind(target + ":", 0) != 0 && !l.empty()) {
                    lines.push_back(l);
                }
            }
        }
        lines.push_back(sam_line);
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(sam_file_).parent_path(), ec);
        std::ofstream out(sam_file_, std::ios::trunc);
        if (!out.is_open()) return "ERR cannot write SAM file";
        for (const auto& l : lines) out << l << "\n";
        out.close();
        chmod(sam_file_.c_str(), 0600);
        return "OK password updated for " + target;
    }

    return "ERR unknown command";
}

} // namespace linuxrdp
