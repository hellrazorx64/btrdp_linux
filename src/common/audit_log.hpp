#pragma once

#include <string>

namespace linuxrdp {

// Appends a timestamped security event to /var/log/linuxrdp/audit.log (0600).
void audit_log(
    const std::string& event,
    const std::string& ip,
    const std::string& user,
    const std::string& detail = "");

} // namespace linuxrdp
