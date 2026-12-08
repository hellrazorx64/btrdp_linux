#include "common/audit_log.hpp"

#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <sys/stat.h>

namespace linuxrdp {

namespace {
std::mutex g_audit_mutex;
constexpr const char* kAuditLogPath = "/var/log/linuxrdp/audit.log";
} // namespace

void audit_log(
    const std::string& event,
    const std::string& ip,
    const std::string& user,
    const std::string& detail) {

    std::lock_guard<std::mutex> lock(g_audit_mutex);

    std::error_code ec;
    std::filesystem::create_directories("/var/log/linuxrdp", ec);
    chmod("/var/log/linuxrdp", 0700);

    std::time_t now = std::time(nullptr);
    std::tm tm_utc{};
    gmtime_r(&now, &tm_utc);

    std::ostringstream ts;
    ts << std::put_time(&tm_utc, "%Y-%m-%dT%H:%M:%SZ");

    std::ofstream out(kAuditLogPath, std::ios::app);
    if (!out.is_open()) return;

    out << ts.str()
        << " EVENT=" << event
        << " ip=" << (ip.empty() ? "-" : ip)
        << " user=" << (user.empty() ? "-" : user);
    if (!detail.empty()) {
        out << " " << detail;
    }
    out << "\n";
    out.close();
    chmod(kAuditLogPath, 0600);
}

} // namespace linuxrdp
