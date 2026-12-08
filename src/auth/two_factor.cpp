#include "auth/two_factor.hpp"

#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <sys/stat.h>

namespace linuxrdp {

namespace {

constexpr const char* kBase32Alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";

std::string user_2fa_path(const std::string& username) {
    return "/etc/linuxrdp/users/" + username + "/2fa.conf";
}

std::vector<uint8_t> base32_decode(const std::string& input) {
    std::vector<uint8_t> out;
    int buffer = 0;
    int bits_left = 0;
    for (char c : input) {
        if (c == '=' || std::isspace(static_cast<unsigned char>(c))) continue;
        char u = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        const char* pos = std::strchr(kBase32Alphabet, u);
        if (!pos) continue;
        buffer = (buffer << 5) | static_cast<int>(pos - kBase32Alphabet);
        bits_left += 5;
        if (bits_left >= 8) {
            bits_left -= 8;
            out.push_back(static_cast<uint8_t>((buffer >> bits_left) & 0xFF));
        }
    }
    return out;
}

uint32_t compute_totp(const std::vector<uint8_t>& key, uint64_t timestep) {
    uint8_t msg[8]{};
    for (int i = 7; i >= 0; --i) {
        msg[i] = static_cast<uint8_t>(timestep & 0xFF);
        timestep >>= 8;
    }

    uint8_t hash[EVP_MAX_MD_SIZE]{};
    unsigned int hash_len = 0;
    HMAC(EVP_sha1(), key.data(), static_cast<int>(key.size()), msg, 8, hash, &hash_len);
    if (hash_len < 20) return 0;

    int offset = hash[hash_len - 1] & 0x0F;
    uint32_t bin =
        ((static_cast<uint32_t>(hash[offset]) & 0x7F) << 24) |
        ((static_cast<uint32_t>(hash[offset + 1]) & 0xFF) << 16) |
        ((static_cast<uint32_t>(hash[offset + 2]) & 0xFF) << 8) |
        (static_cast<uint32_t>(hash[offset + 3]) & 0xFF);
    return bin % 1000000;
}

} // namespace

std::string generate_totp_secret() {
    uint8_t raw[20]{};
    RAND_bytes(raw, sizeof(raw));
    std::string out;
    out.reserve(32);
    int buffer = 0;
    int bits_left = 0;
    for (uint8_t b : raw) {
        buffer = (buffer << 8) | b;
        bits_left += 8;
        while (bits_left >= 5) {
            bits_left -= 5;
            out.push_back(kBase32Alphabet[(buffer >> bits_left) & 0x1F]);
        }
    }
    return out;
}

bool verify_totp_code(const std::string& base32_secret, const std::string& code) {
    if (code.size() != 6) return false;
    for (char c : code) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    }
    uint32_t expected = static_cast<uint32_t>(std::stoul(code));
    auto key = base32_decode(base32_secret);
    if (key.empty()) return false;

    uint64_t now_step = static_cast<uint64_t>(std::time(nullptr)) / 30;
    for (int64_t delta = -1; delta <= 1; ++delta) {
        if (compute_totp(key, static_cast<uint64_t>(static_cast<int64_t>(now_step) + delta)) == expected) {
            return true;
        }
    }
    return false;
}

bool verify_yubikey_otp(const std::string& expected_public_id, const std::string& otp) {
    if (expected_public_id.size() < 12 || otp.size() < 32) return false;
    return otp.rfind(expected_public_id, 0) == 0;
}

User2FAConfig load_user_2fa(const std::string& username) {
    User2FAConfig cfg{};
    if (username.empty()) return cfg;

    std::ifstream in(user_2fa_path(username));
    if (!in.is_open()) return cfg;

    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        if (line.rfind("enabled=", 0) == 0) {
            std::string v = line.substr(8);
            cfg.enabled = (v == "true" || v == "1");
        } else if (line.rfind("factor=", 0) == 0) {
            // Format: factor=<totp|yubikey>|<name>|<secret>
            std::string rest = line.substr(7);
            auto p1 = rest.find('|');
            if (p1 == std::string::npos) continue;
            auto p2 = rest.find('|', p1 + 1);
            if (p2 == std::string::npos) continue;

            TwoFactorEntry e{};
            std::string t = rest.substr(0, p1);
            e.type = (t == "yubikey") ? FactorType::YUBIKEY : FactorType::TOTP;
            e.name = rest.substr(p1 + 1, p2 - p1 - 1);
            e.secret = rest.substr(p2 + 1);
            cfg.factors.push_back(std::move(e));
        }
    }
    return cfg;
}

bool save_user_2fa(const std::string& username, const User2FAConfig& cfg) {
    if (username.empty()) return false;
    std::string path = user_2fa_path(username);
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    chmod("/etc/linuxrdp/users", 0700);
    chmod(std::filesystem::path(path).parent_path().c_str(), 0700);

    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) return false;

    out << "enabled=" << (cfg.enabled ? "true" : "false") << "\n";
    for (const auto& f : cfg.factors) {
        out << "factor=" << (f.type == FactorType::YUBIKEY ? "yubikey" : "totp")
            << "|" << f.name << "|" << f.secret << "\n";
    }
    out.close();
    chmod(path.c_str(), 0600);
    return true;
}

bool verify_user_2fa(const User2FAConfig& cfg, const std::string& input, int factor_index) {
    if (!cfg.enabled || cfg.factors.empty()) return true;

    auto check = [&](const TwoFactorEntry& f) {
        if (f.type == FactorType::TOTP) {
            return verify_totp_code(f.secret, input);
        }
        return verify_yubikey_otp(f.secret, input);
    };

    if (factor_index >= 0 && static_cast<size_t>(factor_index) < cfg.factors.size()) {
        return check(cfg.factors[static_cast<size_t>(factor_index)]);
    }
    for (const auto& f : cfg.factors) {
        if (check(f)) return true;
    }
    return false;
}

} // namespace linuxrdp
