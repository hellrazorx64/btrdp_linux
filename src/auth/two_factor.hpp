#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace linuxrdp {

enum class FactorType {
    TOTP,
    YUBIKEY
};

struct TwoFactorEntry {
    FactorType type = FactorType::TOTP;
    std::string name;       // e.g. "authenticator" or "work-yubikey"
    std::string secret;     // Base32 secret (TOTP) or 12-char ModHex public ID (YubiKey)
};

struct User2FAConfig {
    bool enabled = false;
    std::vector<TwoFactorEntry> factors; // Ordered by priority: index 0 = PRIMARY
};

// Generates a random 160-bit Base32 TOTP secret (32 chars).
std::string generate_totp_secret();

// Verifies a 6-digit RFC 6238 TOTP code (+/- 1 time step = 30s drift tolerance).
bool verify_totp_code(const std::string& base32_secret, const std::string& code);

// Verifies a YubiKey OTP prefix (44-char ModHex starting with enrolled 12-char public ID).
bool verify_yubikey_otp(const std::string& expected_public_id, const std::string& otp);

// Loads / saves /etc/linuxrdp/users/<username>/2fa.conf (root:root 0600).
User2FAConfig load_user_2fa(const std::string& username);
bool save_user_2fa(const std::string& username, const User2FAConfig& cfg);

// Verifies input against a specific factor index (or any factor if index < 0).
bool verify_user_2fa(const User2FAConfig& cfg, const std::string& input, int factor_index = -1);

} // namespace linuxrdp
