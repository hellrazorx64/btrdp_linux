#include "common/config.hpp"
#include "rdp/rdp_server.hpp"
#include "session/session_launcher.hpp"

#include <X11/Xlib.h>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

namespace {
linuxrdp::RdpServer* g_server = nullptr;

void handle_signal(int) {
    if (g_server) {
        g_server->stop();
    }
}

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n"
              << "  --config <path>     Config file (default: /etc/linuxrdp/linuxrdp.conf if present)\n"
              << "  --port <num>        TCP port to listen on (default: 3390)\n"
              << "  --display <dpy>     X11 display to attach (e.g. :10) or 'auto' to launch Xvfb\n"
              << "  --session <cmd>     Desktop session: 'auto', 'xfce4-session', 'startplasma-x11', etc.\n"
              << "  --width <px>        Initial width for managed session (default: 1920)\n"
              << "  --height <px>       Initial height for managed session (default: 1080)\n"
              << "  --cert <path>       TLS certificate path (default: certs/server.crt)\n"
              << "  --key <path>        TLS private key path (default: certs/server.key)\n"
              << "  --max-fps <num>     Max streaming FPS (default: 60)\n"
              << "  --help              Show this help\n";
}
} // namespace

int main(int argc, char** argv) {
    XInitThreads();

    linuxrdp::AppConfig cfg{};

    // Load default system config if present, or explicit --config first.
    std::string config_path = "/etc/linuxrdp/linuxrdp.conf";
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--config") {
            config_path = argv[i + 1];
        }
    }
    if (std::filesystem::exists(config_path)) {
        linuxrdp::load_config_file(config_path, cfg);
    }

    // CLI arguments override config file values.
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--config" && i + 1 < argc) {
            ++i;
        } else if (arg == "--port" && i + 1 < argc) {
            cfg.port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--display" && i + 1 < argc) {
            cfg.display = argv[++i];
        } else if (arg == "--session" && i + 1 < argc) {
            cfg.session_cmd = argv[++i];
        } else if (arg == "--width" && i + 1 < argc) {
            cfg.initial_width = std::atoi(argv[++i]);
        } else if (arg == "--height" && i + 1 < argc) {
            cfg.initial_height = std::atoi(argv[++i]);
        } else if (arg == "--cert" && i + 1 < argc) {
            cfg.cert_file = argv[++i];
        } else if (arg == "--key" && i + 1 < argc) {
            cfg.key_file = argv[++i];
        } else if (arg == "--max-fps" && i + 1 < argc) {
            cfg.max_fps = std::atoi(argv[++i]);
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        }
    }

    linuxrdp::SessionLauncher launcher;
    std::string active_display = launcher.ensure_session(
        cfg.display, cfg.session_cmd, cfg.initial_width, cfg.initial_height);
    if (active_display.empty()) {
        std::cerr << "[main] Failed to acquire X11 display\n";
        return 1;
    }
    cfg.display = active_display;

    linuxrdp::RdpServer server(cfg);
    g_server = &server;
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    bool ok = server.run();
    launcher.shutdown();
    return ok ? 0 : 1;
}
