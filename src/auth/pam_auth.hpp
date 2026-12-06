#pragma once

#include <string>

namespace linuxrdp {

// Authenticates a Linux user against PAM (via libpam.so.0).
// Returns true only if username and password are valid.
bool authenticate_pam(const std::string& username, const std::string& password);

} // namespace linuxrdp
