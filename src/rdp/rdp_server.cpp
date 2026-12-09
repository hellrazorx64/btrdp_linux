#include "rdp/rdp_server.hpp"

#include "auth/pam_auth.hpp"
#include "auth/two_factor.hpp"
#include "capture/x11_capture.hpp"
#include "channels/audio.hpp"
#include "channels/clipboard.hpp"
#include "common/audit_log.hpp"
#include "control/ctl_server.hpp"
#include "encoder/h264_encoder.hpp"
#include "pipeline/activity_classifier.hpp"

#include <X11/extensions/XTest.h>
#include <X11/extensions/Xfixes.h>
#include <X11/keysym.h>
#include <freerdp/channels/channels.h>
#include <freerdp/channels/wtsvc.h>
#include <freerdp/codec/color.h>
#include <freerdp/crypto/certificate.h>
#include <freerdp/crypto/privatekey.h>
#include <freerdp/freerdp.h>
#include <freerdp/listener.h>
#include <freerdp/peer.h>
#include <freerdp/server/disp.h>
#include <freerdp/server/rdpgfx.h>
#include <freerdp/settings.h>
#include <winpr/synch.h>
#include <winpr/wtsapi.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <pwd.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

namespace linuxrdp {

namespace {

struct MonitorSurface {
    uint16_t surface_id = 1;
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    bool is_primary = false;
    std::unique_ptr<H264Encoder> h264;
    bool h264_ready = false;
    bool blacked_out = false;
};

struct PeerSession {
    freerdp_peer* peer = nullptr;
    ServerConfig config;
    SessionLauncher* launcher = nullptr;
    HANDLE vcm = nullptr;
    RdpgfxServerContext* rdpgfx = nullptr;
    DispServerContext* disp = nullptr;
    ClipboardChannel clipboard;
    AudioChannel audio;

    X11Capture capture;
    ActivityClassifier classifier;
    std::vector<MonitorSurface> surfaces;

    std::atomic<bool> activated{false};
    std::atomic<bool> active{false};
    std::atomic<bool> output_suppressed{false};
    std::atomic<bool> gate_pending{false};
    std::atomic<bool> gate_locked{false};
    std::atomic<int32_t> gate_mon_x{0};
    std::atomic<int32_t> gate_mon_y{0};
    std::atomic<int32_t> gate_mon_w{0};
    std::atomic<int32_t> gate_mon_h{0};
    std::atomic<bool> gfx_ready{false};
    std::atomic<bool> avc420_supported{false};
    std::string username;
    std::thread render_thread;

    uint32_t next_frame_id = 1;
    unsigned long last_cursor_serial = 0;
    std::mutex gfx_mutex;
    std::mutex ack_mutex;
    std::unordered_map<uint32_t, std::chrono::steady_clock::time_point> inflight_frames;
};

struct LinuxRdpContext {
    rdpContext _p;
    PeerSession* session;
};

inline PeerSession* get_session(rdpContext* ctx) {
    return reinterpret_cast<LinuxRdpContext*>(ctx)->session;
}

void apply_xrandr_monitors(const std::string& display, const std::vector<MonitorSurface>& surfaces) {
    if (display.empty() || surfaces.empty()) return;

    // Discover all connected Xorg outputs (e.g. DUMMY0, DUMMY1, DUMMY2 with multi-CRTC dummy).
    std::vector<std::string> outputs;
    {
        std::string q = "DISPLAY=" + display + " xrandr 2>/dev/null | awk '/ connected| disconnected/{print $1}'";
        FILE* p = popen(q.c_str(), "r");
        if (p) {
            char buf[128]{};
            while (std::fgets(buf, sizeof(buf), p)) {
                std::string s = buf;
                while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
                if (!s.empty()) outputs.push_back(s);
            }
            pclose(p);
        }
    }

    if (surfaces.size() == 1) {
        if (!outputs.empty()) {
            const auto& ms = surfaces[0];
            std::string mname = "rdp_" + std::to_string(ms.width) + "x" + std::to_string(ms.height);
            std::string cmd = "DISPLAY=" + display + " sh -c '"
                "ML=$(cvt " + std::to_string(ms.width) + " " + std::to_string(ms.height) +
                " 60 | awk \"/Modeline/{sub(/^.*Modeline \\\"[^\\\"]+\\\" /,\\\"\\\"); print}\"); "
                "xrandr --newmode " + mname + " $ML 2>/dev/null || true; "
                "xrandr --addmode " + outputs[0] + " " + mname + " 2>/dev/null || true; "
                "xrandr --output " + outputs[0] + " --mode " + mname + " --pos 0x0 --primary'";
            (void)std::system(cmd.c_str());
        }
        return;
    }

    // If Xorg exposes >= surfaces.size() real CRTC outputs (e.g. DUMMY0..DUMMY3),
    // configure each output natively so XFCE/KDE/MATE see true physical monitors!
    if (outputs.size() >= surfaces.size()) {
        std::string cmd = "DISPLAY=" + display + " sh -c '";
        for (size_t i = 0; i < surfaces.size(); ++i) {
            const auto& ms = surfaces[i];
            std::string mname = "rdp_" + std::to_string(ms.width) + "x" + std::to_string(ms.height);
            cmd += "ML=$(cvt " + std::to_string(ms.width) + " " + std::to_string(ms.height) +
                   " 60 | awk \"/Modeline/{sub(/^.*Modeline \\\"[^\\\"]+\\\" /,\\\"\\\"); print}\"); "
                   "xrandr --newmode " + mname + " $ML 2>/dev/null || true; "
                   "xrandr --addmode " + outputs[i] + " " + mname + " 2>/dev/null || true; ";
        }
        cmd += "xrandr";
        for (size_t i = 0; i < surfaces.size(); ++i) {
            const auto& ms = surfaces[i];
            std::string mname = "rdp_" + std::to_string(ms.width) + "x" + std::to_string(ms.height);
            cmd += " --output " + outputs[i] + " --mode " + mname +
                   " --pos " + std::to_string(ms.x) + "x" + std::to_string(ms.y);
            if (ms.is_primary) cmd += " --primary";
        }
        cmd += "'";
        int rc = std::system(cmd.c_str());
        std::cout << "[xrandr] Configured " << surfaces.size()
                  << " real multi-CRTC outputs on " << display << " (rc=" << rc << ")\n";
        return;
    }

    // Fallback (e.g. 5-8 monitors when dummy driver has 4 CRTCs):
    // First resize the primary output to the full multi-monitor bounding box,
    // then create XRandR 1.5 logical monitors for all screens.
    std::string out_name = outputs.empty() ? "none" : outputs[0];
    if (out_name != "none") {
        int32_t total_w = 0, total_h = 0;
        for (const auto& ms : surfaces) {
            total_w = std::max(total_w, ms.x + ms.width);
            total_h = std::max(total_h, ms.y + ms.height);
        }
        if (total_w > 0 && total_h > 0) {
            std::string mname = "rdp_all_" + std::to_string(total_w) + "x" + std::to_string(total_h);
            std::string fb_cmd = "DISPLAY=" + display + " sh -c '"
                "ML=$(cvt " + std::to_string(total_w) + " " + std::to_string(total_h) +
                " 60 | awk \"/Modeline/{sub(/^.*Modeline \\\"[^\\\"]+\\\" /,\\\"\\\"); print}\"); "
                "xrandr --newmode " + mname + " $ML 2>/dev/null || true; "
                "xrandr --addmode " + out_name + " " + mname + " 2>/dev/null || true; "
                "xrandr --output " + out_name + " --mode " + mname + " --pos 0x0 2>/dev/null || "
                "xrandr --fb " + std::to_string(total_w) + "x" + std::to_string(total_h) + " 2>/dev/null || true'";
            (void)std::system(fb_cmd.c_str());
        }
    }
    for (size_t i = 0; i < surfaces.size(); ++i) {
        const auto& ms = surfaces[i];
        int32_t w_mm = std::max(1, ms.width * 254 / 960);
        int32_t h_mm = std::max(1, ms.height * 254 / 960);
        std::string name = "RDP-" + std::to_string(i);
        std::string output_arg = (i == 0) ? out_name : "none";
        std::string cmd = "DISPLAY=" + display + " xrandr --delmonitor " + name +
                          " >/dev/null 2>&1; DISPLAY=" + display +
                          " xrandr --setmonitor " + name + " " +
                          std::to_string(ms.width) + "/" + std::to_string(w_mm) + "x" +
                          std::to_string(ms.height) + "/" + std::to_string(h_mm) + "+" +
                          std::to_string(ms.x) + "+" + std::to_string(ms.y) +
                          " " + output_arg;
        (void)std::system(cmd.c_str());
    }
    std::cout << "[xrandr] Configured " << surfaces.size()
              << " logical XRandR 1.5 monitors on " << display
              << " (claimed output: " << out_name << ")\n";
}

UINT on_disp_monitor_layout(
    DispServerContext* context,
    const DISPLAY_CONTROL_MONITOR_LAYOUT_PDU* pdu) {

    auto* session = static_cast<PeerSession*>(context->custom);
    if (!pdu || pdu->NumMonitors == 0 || !session->rdpgfx) {
        return CHANNEL_RC_OK;
    }

    int32_t min_x = pdu->Monitors[0].Left;
    int32_t min_y = pdu->Monitors[0].Top;
    int32_t max_x = pdu->Monitors[0].Left + static_cast<int32_t>(pdu->Monitors[0].Width);
    int32_t max_y = pdu->Monitors[0].Top + static_cast<int32_t>(pdu->Monitors[0].Height);

    for (UINT32 i = 1; i < pdu->NumMonitors; ++i) {
        min_x = std::min(min_x, pdu->Monitors[i].Left);
        min_y = std::min(min_y, pdu->Monitors[i].Top);
        max_x = std::max(max_x, pdu->Monitors[i].Left + static_cast<int32_t>(pdu->Monitors[i].Width));
        max_y = std::max(max_y, pdu->Monitors[i].Top + static_cast<int32_t>(pdu->Monitors[i].Height));
    }

    int32_t total_w = std::max(320, (max_x - min_x) & ~1);
    int32_t total_h = std::max(200, (max_y - min_y) & ~1);

    std::cout << "[disp] Monitor layout request: " << pdu->NumMonitors
              << " monitor(s), total=" << total_w << "x" << total_h << "\n";

    std::lock_guard<std::mutex> lock(session->gfx_mutex);
    session->gfx_ready = false;

    // Best-effort X11 framebuffer resize via xrandr (safe if driver doesn't support it).
    if (!session->config.display.empty()) {
        std::string cmd = "DISPLAY=" + session->config.display +
                          " xrandr --fb " + std::to_string(total_w) + "x" +
                          std::to_string(total_h) + " >/dev/null 2>&1";
        (void)std::system(cmd.c_str());
    }

    if (!session->capture.reinit()) {
        std::cerr << "[disp] X11Capture reinit failed\n";
        return CHANNEL_RC_OK;
    }

    for (const auto& s : session->surfaces) {
        RDPGFX_DELETE_SURFACE_PDU del_surf{};
        del_surf.surfaceId = s.surface_id;
        session->rdpgfx->DeleteSurface(session->rdpgfx, &del_surf);
    }
    session->surfaces.clear();

    std::vector<MONITOR_DEF> monitors;
    monitors.reserve(pdu->NumMonitors);
    for (UINT32 i = 0; i < pdu->NumMonitors; ++i) {
        int32_t mx = pdu->Monitors[i].Left - min_x;
        int32_t my = pdu->Monitors[i].Top - min_y;
        int32_t mw = std::min<int32_t>(static_cast<int32_t>(pdu->Monitors[i].Width), session->capture.width() - mx);
        int32_t mh = std::min<int32_t>(static_cast<int32_t>(pdu->Monitors[i].Height), session->capture.height() - my);
        if (mw <= 0 || mh <= 0) continue;

        MONITOR_DEF m{};
        m.left = pdu->Monitors[i].Left;
        m.top = pdu->Monitors[i].Top;
        m.right = pdu->Monitors[i].Left + mw - 1;
        m.bottom = pdu->Monitors[i].Top + mh - 1;
        m.flags = (pdu->Monitors[i].Flags & DISPLAY_CONTROL_MONITOR_PRIMARY) ? MONITOR_PRIMARY : 0;
        monitors.push_back(m);

        MonitorSurface ms{};
        ms.surface_id = static_cast<uint16_t>(session->surfaces.size() + 1);
        ms.x = mx;
        ms.y = my;
        ms.width = mw;
        ms.height = mh;
        ms.is_primary = (m.flags & MONITOR_PRIMARY) != 0;
        ms.h264 = std::make_unique<H264Encoder>();
        ms.h264_ready = ms.h264->init(mw, mh, session->config.max_fps,
                                      session->config.max_bitrate_kbps,
                                      session->config.graphics_mode == "super");
        session->surfaces.push_back(std::move(ms));
    }

    RDPGFX_RESET_GRAPHICS_PDU reset{};
    reset.width = static_cast<UINT32>(session->capture.width());
    reset.height = static_cast<UINT32>(session->capture.height());
    reset.monitorCount = static_cast<UINT32>(monitors.size());
    reset.monitorDefArray = monitors.data();
    session->rdpgfx->ResetGraphics(session->rdpgfx, &reset);

    for (const auto& ms : session->surfaces) {
        RDPGFX_CREATE_SURFACE_PDU create_surf{};
        create_surf.surfaceId = ms.surface_id;
        create_surf.width = static_cast<UINT16>(ms.width);
        create_surf.height = static_cast<UINT16>(ms.height);
        create_surf.pixelFormat = GFX_PIXEL_FORMAT_XRGB_8888;
        session->rdpgfx->CreateSurface(session->rdpgfx, &create_surf);

        RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU map_out{};
        map_out.surfaceId = ms.surface_id;
        map_out.outputOriginX = static_cast<UINT32>(ms.x);
        map_out.outputOriginY = static_cast<UINT32>(ms.y);
        session->rdpgfx->MapSurfaceToOutput(session->rdpgfx, &map_out);
    }

    apply_xrandr_monitors(session->config.display, session->surfaces);
    session->gfx_ready = true;
    return CHANNEL_RC_OK;
}

UINT on_rdpgfx_caps_advertise(
    RdpgfxServerContext* context,
    const RDPGFX_CAPS_ADVERTISE_PDU* capsAdvertise) {

    auto* session = static_cast<PeerSession*>(context->custom);
    RDPGFX_CAPS_CONFIRM_PDU confirm{};
    RDPGFX_CAPSET selected{};

    bool found = false;
    for (UINT16 i = 0; i < capsAdvertise->capsSetCount; ++i) {
        const auto& cap = capsAdvertise->capsSets[i];
        if (cap.version == RDPGFX_CAPVERSION_81 &&
            (cap.flags & RDPGFX_CAPS_FLAG_AVC420_ENABLED)) {
            selected = cap;
            selected.flags = RDPGFX_CAPS_FLAG_AVC420_ENABLED;
            session->avc420_supported = true;
            found = true;
            break;
        }
    }
    if (!found) {
        for (UINT16 i = 0; i < capsAdvertise->capsSetCount; ++i) {
            const auto& cap = capsAdvertise->capsSets[i];
            if (cap.version >= RDPGFX_CAPVERSION_10 &&
                !(cap.flags & RDPGFX_CAPS_FLAG_AVC_DISABLED)) {
                selected = cap;
                selected.flags = 0;
                session->avc420_supported = true;
                found = true;
                break;
            }
        }
    }
    if (!found && capsAdvertise->capsSetCount > 0) {
        selected = capsAdvertise->capsSets[0];
        session->avc420_supported = false;
    }

    confirm.capsSet = &selected;
    UINT status = context->CapsConfirm(context, &confirm);
    if (status != CHANNEL_RC_OK) {
        std::cerr << "[rdpgfx] CapsConfirm failed: " << status << "\n";
        return status;
    }

    // Reset graphics using the client's actual monitor layout (supports multi-monitor fullscreen).
    rdpSettings* settings = session->peer->context->settings;
    UINT32 mon_count = freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount);
    const auto* client_mons = static_cast<const rdpMonitor*>(
        freerdp_settings_get_pointer(settings, FreeRDP_MonitorDefArray));

    std::vector<MONITOR_DEF> monitors;
    session->surfaces.clear();
    if (mon_count > 0 && mon_count <= 16 && client_mons) {
        int32_t min_x = client_mons[0].x;
        int32_t min_y = client_mons[0].y;
        for (UINT32 i = 1; i < mon_count; ++i) {
            min_x = std::min(min_x, client_mons[i].x);
            min_y = std::min(min_y, client_mons[i].y);
        }
        monitors.reserve(mon_count);
        for (UINT32 i = 0; i < mon_count; ++i) {
            int32_t mx = client_mons[i].x - min_x;
            int32_t my = client_mons[i].y - min_y;
            int32_t mw = std::min<int32_t>(client_mons[i].width, session->capture.width() - mx);
            int32_t mh = std::min<int32_t>(client_mons[i].height, session->capture.height() - my);
            if (mw <= 0 || mh <= 0) continue;

            MONITOR_DEF m{};
            m.left = client_mons[i].x;
            m.top = client_mons[i].y;
            m.right = client_mons[i].x + mw - 1;
            m.bottom = client_mons[i].y + mh - 1;
            m.flags = client_mons[i].is_primary ? MONITOR_PRIMARY : 0;
            monitors.push_back(m);

            MonitorSurface ms{};
            ms.surface_id = static_cast<uint16_t>(session->surfaces.size() + 1);
            ms.x = mx;
            ms.y = my;
            ms.width = mw;
            ms.height = mh;
            ms.is_primary = (m.flags & MONITOR_PRIMARY) != 0;
            ms.h264 = std::make_unique<H264Encoder>();
            ms.h264_ready = ms.h264->init(mw, mh, session->config.max_fps);
            session->surfaces.push_back(std::move(ms));
        }
    }
    if (session->surfaces.empty()) {
        MONITOR_DEF m{};
        m.left = 0;
        m.top = 0;
        m.right = session->capture.width() - 1;
        m.bottom = session->capture.height() - 1;
        m.flags = MONITOR_PRIMARY;
        monitors.push_back(m);

        MonitorSurface ms{};
        ms.surface_id = 1;
        ms.x = 0;
        ms.y = 0;
        ms.width = session->capture.width();
        ms.height = session->capture.height();
        ms.is_primary = true;
        ms.h264 = std::make_unique<H264Encoder>();
        ms.h264_ready = ms.h264->init(ms.width, ms.height, session->config.max_fps,
                                      session->config.max_bitrate_kbps,
                                      session->config.graphics_mode == "super");
        session->surfaces.push_back(std::move(ms));
    }

    int32_t gfx_w = 0;
    int32_t gfx_h = 0;
    for (const auto& ms : session->surfaces) {
        gfx_w = std::max(gfx_w, ms.x + ms.width);
        gfx_h = std::max(gfx_h, ms.y + ms.height);
    }
    if (gfx_w <= 0) gfx_w = session->capture.width();
    if (gfx_h <= 0) gfx_h = session->capture.height();

    RDPGFX_RESET_GRAPHICS_PDU reset{};
    reset.width = static_cast<UINT32>(gfx_w);
    reset.height = static_cast<UINT32>(gfx_h);
    reset.monitorCount = static_cast<UINT32>(monitors.size());
    reset.monitorDefArray = monitors.data();
    status = context->ResetGraphics(context, &reset);
    if (status != CHANNEL_RC_OK) {
        std::cerr << "[rdpgfx] ResetGraphics failed: " << status << "\n";
        return status;
    }

    for (const auto& ms : session->surfaces) {
        RDPGFX_CREATE_SURFACE_PDU create_surf{};
        create_surf.surfaceId = ms.surface_id;
        create_surf.width = static_cast<UINT16>(ms.width);
        create_surf.height = static_cast<UINT16>(ms.height);
        create_surf.pixelFormat = GFX_PIXEL_FORMAT_XRGB_8888;
        status = context->CreateSurface(context, &create_surf);
        if (status != CHANNEL_RC_OK) {
            std::cerr << "[rdpgfx] CreateSurface failed: " << status << "\n";
            return status;
        }

        RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU map_out{};
        map_out.surfaceId = ms.surface_id;
        map_out.outputOriginX = static_cast<UINT32>(ms.x);
        map_out.outputOriginY = static_cast<UINT32>(ms.y);
        status = context->MapSurfaceToOutput(context, &map_out);
        if (status != CHANNEL_RC_OK) {
            std::cerr << "[rdpgfx] MapSurfaceToOutput failed: " << status << "\n";
            return status;
        }
    }

    apply_xrandr_monitors(session->config.display, session->surfaces);
    session->gfx_ready = true;
    std::cout << "[rdpgfx] " << session->surfaces.size() << " monitor surface(s) ready (total "
              << session->capture.width() << "x" << session->capture.height()
              << "), cap=0x" << std::hex << selected.version << std::dec
              << ", AVC420=" << (session->avc420_supported ? "yes" : "no") << "\n";
    return CHANNEL_RC_OK;
}

UINT on_rdpgfx_frame_ack(
    RdpgfxServerContext* context,
    const RDPGFX_FRAME_ACKNOWLEDGE_PDU* ack) {

    auto* session = static_cast<PeerSession*>(context->custom);
    auto now = std::chrono::steady_clock::now();

    std::lock_guard<std::mutex> lock(session->ack_mutex);
    auto it = session->inflight_frames.find(ack->frameId);
    double rtt_ms = 10.0;
    if (it != session->inflight_frames.end()) {
        rtt_ms = std::chrono::duration<double, std::milli>(now - it->second).count();
        session->inflight_frames.erase(it);
    }
    session->classifier.on_frame_ack(
        static_cast<uint32_t>(session->inflight_frames.size()), rtt_ms);
    return CHANNEL_RC_OK;
}

void send_crisp_frame(
    PeerSession* session,
    const MonitorSurface& ms,
    const CapturedFrame& frame,
    const std::vector<Rect>& local_rects,
    uint32_t frame_id) {

    std::lock_guard<std::mutex> lock(session->gfx_mutex);
    RDPGFX_START_FRAME_PDU start{};
    start.frameId = frame_id;
    start.timestamp = frame_id * 16;
    session->rdpgfx->StartFrame(session->rdpgfx, &start);

    constexpr int32_t kTileSize = 64;
    std::vector<uint8_t> tile;

    for (const auto& r : local_rects) {
        for (int32_t ty = r.y; ty < r.y + r.height; ty += kTileSize) {
            int32_t th = std::min(kTileSize, r.y + r.height - ty);
            for (int32_t tx = r.x; tx < r.x + r.width; tx += kTileSize) {
                int32_t tw = std::min(kTileSize, r.x + r.width - tx);

                tile.resize(static_cast<size_t>(tw) * th * 4);
                for (int32_t row = 0; row < th; ++row) {
                    const uint8_t* src = frame.bgra_data +
                                         static_cast<size_t>(ms.y + ty + row) * frame.stride +
                                         static_cast<size_t>(ms.x + tx) * 4;
                    std::memcpy(tile.data() + static_cast<size_t>(row) * tw * 4,
                                src,
                                static_cast<size_t>(tw) * 4);
                }

                RDPGFX_SURFACE_COMMAND cmd{};
                cmd.surfaceId = ms.surface_id;
                cmd.codecId = RDPGFX_CODECID_UNCOMPRESSED;
                cmd.format = PIXEL_FORMAT_BGRX32;
                cmd.left = static_cast<UINT32>(tx);
                cmd.top = static_cast<UINT32>(ty);
                cmd.right = static_cast<UINT32>(tx + tw);
                cmd.bottom = static_cast<UINT32>(ty + th);
                cmd.width = static_cast<UINT32>(tw);
                cmd.height = static_cast<UINT32>(th);
                cmd.length = static_cast<UINT32>(tile.size());
                cmd.data = tile.data();

                session->rdpgfx->SurfaceCommand(session->rdpgfx, &cmd);
            }
        }
    }

    RDPGFX_END_FRAME_PDU end{};
    end.frameId = frame_id;
    session->rdpgfx->EndFrame(session->rdpgfx, &end);
}

void send_avc420_frame(
    PeerSession* session,
    const MonitorSurface& ms,
    const EncodedH264Frame& encoded,
    uint32_t frame_id) {

    std::lock_guard<std::mutex> lock(session->gfx_mutex);

    RDPGFX_START_FRAME_PDU start{};
    start.frameId = frame_id;
    start.timestamp = frame_id * 16;

    RDPGFX_END_FRAME_PDU end{};
    end.frameId = frame_id;

    RDPGFX_AVC420_BITMAP_STREAM avc420{};
    RECTANGLE_16 region{};
    region.left = 0;
    region.top = 0;
    region.right = static_cast<UINT16>(ms.width & ~1);
    region.bottom = static_cast<UINT16>(ms.height & ~1);

    RDPGFX_H264_QUANT_QUALITY quant{};
    quant.qp = static_cast<BYTE>(encoded.qp);
    quant.p = 0;
    quant.qualityVal = 80;

    avc420.meta.numRegionRects = 1;
    avc420.meta.regionRects = &region;
    avc420.meta.quantQualityVals = &quant;
    avc420.length = static_cast<UINT32>(encoded.annexb_data.size());
    avc420.data = const_cast<BYTE*>(encoded.annexb_data.data());

    RDPGFX_SURFACE_COMMAND cmd{};
    cmd.surfaceId = ms.surface_id;
    cmd.codecId = RDPGFX_CODECID_AVC420;
    cmd.format = PIXEL_FORMAT_BGRX32;
    cmd.left = 0;
    cmd.top = 0;
    cmd.right = static_cast<UINT32>(ms.width & ~1);
    cmd.bottom = static_cast<UINT32>(ms.height & ~1);
    cmd.width = static_cast<UINT32>(ms.width & ~1);
    cmd.height = static_cast<UINT32>(ms.height & ~1);
    cmd.extra = &avc420;

    UINT status = session->rdpgfx->SurfaceFrameCommand(session->rdpgfx, &cmd, &start, &end);
    if (status != CHANNEL_RC_OK) {
        std::cerr << "[rdpgfx] SurfaceFrameCommand(AVC420) failed: " << status << "\n";
    } else if (frame_id <= 3) {
        std::cout << "[rdpgfx] Sent AVC420 frame #" << frame_id
                  << " on surface " << ms.surface_id
                  << " (" << encoded.annexb_data.size() << " bytes)\n";
    }
}

const char* mode_name(StreamMode m) {
    switch (m) {
        case StreamMode::STATIC_CRISP: return "STATIC_CRISP (4:4:4 lossless)";
        case StreamMode::STREAMING_FLUID: return "STREAMING_FLUID (H.264 AVC420)";
        case StreamMode::RECONSTRUCTING: return "RECONSTRUCTING (4:4:4 settle)";
    }
    return "UNKNOWN";
}

void update_cursor_shape(PeerSession* session) {
    Display* dpy = session->capture.display();
    if (!dpy || !session->peer || !session->peer->context ||
        !session->peer->context->update || !session->peer->context->update->pointer ||
        !session->peer->context->update->pointer->PointerNew) {
        return;
    }

    XFixesCursorImage* img = XFixesGetCursorImage(dpy);
    if (!img) return;

    if (img->cursor_serial == session->last_cursor_serial ||
        img->width == 0 || img->height == 0 ||
        img->width > 96 || img->height > 96) {
        XFree(img);
        return;
    }
    session->last_cursor_serial = img->cursor_serial;

    const uint16_t w = img->width;
    const uint16_t h = img->height;
    std::vector<uint8_t> xor_mask(static_cast<size_t>(w) * h * 4, 0);
    const size_t and_stride = ((w + 7) / 8 + 1) & ~1u;
    std::vector<uint8_t> and_mask(and_stride * h, 0);

    // RDP 32-bit color pointers are bottom-up BGRA.
    for (uint16_t y = 0; y < h; ++y) {
        uint16_t dst_y = static_cast<uint16_t>(h - 1 - y);
        for (uint16_t x = 0; x < w; ++x) {
            uint32_t px = static_cast<uint32_t>(img->pixels[static_cast<size_t>(y) * w + x]);
            size_t dst_off = (static_cast<size_t>(dst_y) * w + x) * 4;
            xor_mask[dst_off + 0] = static_cast<uint8_t>(px & 0xFF);
            xor_mask[dst_off + 1] = static_cast<uint8_t>((px >> 8) & 0xFF);
            xor_mask[dst_off + 2] = static_cast<uint8_t>((px >> 16) & 0xFF);
            xor_mask[dst_off + 3] = static_cast<uint8_t>((px >> 24) & 0xFF);
        }
    }

    POINTER_NEW_UPDATE ptr{};
    ptr.xorBpp = 32;
    ptr.colorPtrAttr.cacheIndex = 0;
    ptr.colorPtrAttr.hotSpotX = std::min<uint16_t>(img->xhot, static_cast<uint16_t>(w - 1));
    ptr.colorPtrAttr.hotSpotY = std::min<uint16_t>(img->yhot, static_cast<uint16_t>(h - 1));
    ptr.colorPtrAttr.width = w;
    ptr.colorPtrAttr.height = h;
    ptr.colorPtrAttr.lengthAndMask = static_cast<UINT32>(and_mask.size());
    ptr.colorPtrAttr.lengthXorMask = static_cast<UINT32>(xor_mask.size());
    ptr.colorPtrAttr.andMaskData = and_mask.data();
    ptr.colorPtrAttr.xorMaskData = xor_mask.data();

    {
        std::lock_guard<std::mutex> lock(session->gfx_mutex);
        session->peer->context->update->pointer->PointerNew(session->peer->context, &ptr);
    }
    XFree(img);
}

bool read_gate_lock(const std::string& display, int32_t& gx, int32_t& gy, int32_t& gw, int32_t& gh) {
    std::string tag = display.empty() ? "0" : display;
    for (char& ch : tag) {
        if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_' && ch != '.' && ch != '-') {
            ch = '_';
        }
    }
    std::string path = "/tmp/btrdp-2fa-gate-" + tag + ".lock";
    std::ifstream in(path);
    if (!in) return false;
    pid_t pid = 0;
    if (!(in >> pid >> gx >> gy >> gw >> gh)) return false;
    if (pid <= 0 || kill(pid, 0) != 0) return false;
    return gw > 10 && gh > 10;
}

void send_solid_black_frame(PeerSession* session, MonitorSurface& ms, uint32_t frame_id) {
    if (!session->rdpgfx || !session->gfx_ready) return;
    std::lock_guard<std::mutex> lock(session->gfx_mutex);
    RDPGFX_START_FRAME_PDU start{};
    start.frameId = frame_id;
    start.timestamp = frame_id * 16;
    session->rdpgfx->StartFrame(session->rdpgfx, &start);

    RDPGFX_SOLID_FILL_PDU fill{};
    fill.surfaceId = ms.surface_id;
    fill.fillPixel = {0x18, 0x13, 0x11, 0xFF}; // #111318 in BGRA
    RECTANGLE_16 rect{};
    rect.left = 0;
    rect.top = 0;
    rect.right = static_cast<UINT16>(ms.width);
    rect.bottom = static_cast<UINT16>(ms.height);
    fill.fillRectCount = 1;
    fill.fillRects = &rect;
    session->rdpgfx->SolidFill(session->rdpgfx, &fill);

    RDPGFX_END_FRAME_PDU end{};
    end.frameId = frame_id;
    session->rdpgfx->EndFrame(session->rdpgfx, &end);
}

void render_loop(PeerSession* session) {
    CapturedFrame frame{};
    EncodedH264Frame encoded{};

    while (session->active && !session->gfx_ready) {
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    if (!session->active) return;

    auto last_cursor_check = std::chrono::steady_clock::now();
    while (session->active) {
        if (session->output_suppressed || session->gate_pending) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        auto now = std::chrono::steady_clock::now();

        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_cursor_check).count() >= 50) {
            last_cursor_check = now;
            update_cursor_shape(session);
        }

        // Backpressure: don't flood mstsc.exe if >= 4 frames are still unacknowledged
        // (with a 500ms staleness timeout so we never stall).
        {
            std::lock_guard<std::mutex> lock(session->ack_mutex);
            for (auto it = session->inflight_frames.begin(); it != session->inflight_frames.end();) {
                if (std::chrono::duration_cast<std::chrono::milliseconds>(now - it->second).count() > 500) {
                    it = session->inflight_frames.erase(it);
                } else {
                    ++it;
                }
            }
            if (session->inflight_frames.size() >= 4) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }
        }

        bool reconstruct_idle = session->classifier.should_reconstruct_idle(now);

        if (!session->capture.capture(frame, reconstruct_idle)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
            continue;
        }

        StreamDecision decision = session->classifier.on_frame(
            frame.width, frame.height, frame.dirty_rects, now);

        if (reconstruct_idle) {
            decision.mode = StreamMode::RECONSTRUCTING;
            decision.trigger_reconstruction = true;
            std::cout << "[pipeline] Mode -> " << mode_name(decision.mode) << "\n";
        } else if (decision.mode_changed) {
            std::cout << "[pipeline] Mode -> " << mode_name(decision.mode)
                      << " (dirty=" << static_cast<int>(decision.dirty_ratio * 100) << "%)\n";
        }

        int32_t gx = 0, gy = 0, gw = 0, gh = 0;
        bool gate_locked = read_gate_lock(session->config.display, gx, gy, gw, gh);
        int32_t gcx = gx + gw / 2;
        int32_t gcy = gy + gh / 2;
        if (gate_locked) {
            bool matched = false;
            for (const auto& ms : session->surfaces) {
                if (ms.x <= gcx && gcx < ms.x + ms.width && ms.y <= gcy && gcy < ms.y + ms.height) {
                    session->gate_mon_x = ms.x;
                    session->gate_mon_y = ms.y;
                    session->gate_mon_w = ms.width;
                    session->gate_mon_h = ms.height;
                    matched = true;
                    break;
                }
            }
            if (!matched && !session->surfaces.empty()) {
                const auto& ms0 = session->surfaces[0];
                session->gate_mon_x = ms0.x;
                session->gate_mon_y = ms0.y;
                session->gate_mon_w = ms0.width;
                session->gate_mon_h = ms0.height;
            }
        }
        session->gate_locked = gate_locked;

        for (auto& ms : session->surfaces) {
            bool is_modal_mon = !gate_locked ||
                (ms.x == session->gate_mon_x && ms.y == session->gate_mon_y &&
                 ms.width == session->gate_mon_w && ms.height == session->gate_mon_h);

            if (gate_locked && !is_modal_mon) {
                if (!ms.blacked_out) {
                    uint32_t frame_id = session->next_frame_id++;
                    {
                        std::lock_guard<std::mutex> lock(session->ack_mutex);
                        session->inflight_frames[frame_id] = now;
                    }
                    send_solid_black_frame(session, ms, frame_id);
                    ms.blacked_out = true;
                }
                continue;
            }

            bool unblacked = false;
            if (ms.blacked_out) {
                ms.blacked_out = false;
                unblacked = true;
            }

            std::vector<Rect> local_rects;
            if (frame.full_frame || unblacked) {
                local_rects.push_back({0, 0, ms.width, ms.height});
            } else {
                for (const auto& r : frame.dirty_rects) {
                    int32_t x1 = std::max(r.x, ms.x);
                    int32_t y1 = std::max(r.y, ms.y);
                    int32_t x2 = std::min(r.x + r.width, ms.x + ms.width);
                    int32_t y2 = std::min(r.y + r.height, ms.y + ms.height);
                    if (x2 > x1 && y2 > y1) {
                        local_rects.push_back({x1 - ms.x, y1 - ms.y, x2 - x1, y2 - y1});
                    }
                }
            }
            if (local_rects.empty()) continue;

            uint32_t frame_id = session->next_frame_id++;
            {
                std::lock_guard<std::mutex> lock(session->ack_mutex);
                session->inflight_frames[frame_id] = now;
            }

            // Only send uncompressed 4:4:4 tiles for tiny dirty updates (<4% of monitor,
            // e.g. typing/cursor/tooltips). Larger updates (opening windows, scrolling,
            // motion, and settle passes) always use H.264 AVC420 so we never flood TCP
            // with multi-megabyte raw bitmaps.
            int64_t mon_dirty_area = 0;
            for (const auto& r : local_rects) mon_dirty_area += r.area();
            double mon_dirty_ratio = static_cast<double>(mon_dirty_area) /
                                     std::max<int64_t>(1, static_cast<int64_t>(ms.width) * ms.height);

            const bool use_avc420 =
                ms.h264_ready &&
                session->avc420_supported &&
                (frame.full_frame || unblacked ||
                 decision.trigger_reconstruction ||
                 decision.mode == StreamMode::STREAMING_FLUID ||
                 mon_dirty_ratio >= 0.015);

            if (use_avc420) {
                const uint8_t* mon_ptr = frame.bgra_data +
                                         static_cast<size_t>(ms.y) * frame.stride +
                                         static_cast<size_t>(ms.x) * 4;
                int32_t qp = decision.trigger_reconstruction ? 14 : decision.target_qp;
                if (ms.h264->encode_bgra(
                        mon_ptr, frame.stride, qp,
                        decision.force_keyframe || frame.full_frame || unblacked || decision.trigger_reconstruction,
                        encoded)) {
                    send_avc420_frame(session, ms, encoded, frame_id);
                }
            } else {
                send_crisp_frame(session, ms, frame, local_rects, frame_id);
            }
        }

        int frame_ms = std::max(1, 1000 / std::max(1, decision.target_fps));
        auto deadline = now + std::chrono::milliseconds(frame_ms);
        if (std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_until(deadline);
        }
    }
}

BOOL on_peer_post_connect(freerdp_peer* client) {
    auto* session = get_session(client->context);
    rdpSettings* settings = client->context->settings;

    std::string client_ip = client->hostname ? client->hostname : "-";
    bool enable_nla = !session->config.nla_sam_file.empty() &&
                      std::filesystem::exists(session->config.nla_sam_file);
    if (enable_nla) {
        const char* user = freerdp_settings_get_string(settings, FreeRDP_Username);
        if (!user || user[0] == '\0') {
            std::cerr << "[auth] Rejected unauthenticated connection (NLA required)\n";
            audit_log("AUTH_FAIL", client_ip, "-", "reason=empty_username");
            return FALSE;
        }
        ControlServer::set_user_ip(user, client_ip);
        audit_log("AUTH_OK", client_ip, user, "method=nla");
    } else {
        audit_log("CONNECT_OK", client_ip, "-", "method=tls");
    }

    // Match the exact fullscreen / multi-monitor bounding box requested by Windows mstsc.exe.
    int32_t req_w = static_cast<int32_t>(freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth));
    int32_t req_h = static_cast<int32_t>(freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight));
    UINT32 mon_count = freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount);
    const auto* client_mons = static_cast<const rdpMonitor*>(
        freerdp_settings_get_pointer(settings, FreeRDP_MonitorDefArray));
    if (mon_count > 0 && mon_count <= 16 && client_mons) {
        int32_t min_x = client_mons[0].x;
        int32_t min_y = client_mons[0].y;
        int32_t max_x = client_mons[0].x + client_mons[0].width;
        int32_t max_y = client_mons[0].y + client_mons[0].height;
        for (UINT32 i = 1; i < mon_count; ++i) {
            min_x = std::min(min_x, client_mons[i].x);
            min_y = std::min(min_y, client_mons[i].y);
            max_x = std::max(max_x, client_mons[i].x + client_mons[i].width);
            max_y = std::max(max_y, client_mons[i].y + client_mons[i].height);
        }
        req_w = max_x - min_x;
        req_h = max_y - min_y;
    }
    if (req_w < 320) req_w = session->config.initial_width;
    if (req_h < 200) req_h = session->config.initial_height;
    req_w &= ~1;
    req_h &= ~1;

    if (session->launcher) {
        const char* user_cstr = freerdp_settings_get_string(settings, FreeRDP_Username);
        session->username = user_cstr ? user_cstr : "";
        std::string dpy = session->launcher->ensure_session(
            session->config.display, session->config.session_cmd, req_w, req_h, session->username);
        if (dpy.empty()) {
            std::cerr << "[rdp] Failed to start or attach X11 session\n";
            return FALSE;
        }
        session->config.display = dpy;

        // If reconnecting with a different monitor count/layout (e.g. 3 -> 5 or 3 -> 1),
        // resize the existing X11 framebuffer before X11Capture::init() reads root bounds.
        std::string fb_cmd = "DISPLAY=" + dpy + " xrandr --fb " +
                             std::to_string(req_w) + "x" + std::to_string(req_h) +
                             " >/dev/null 2>&1";
        (void)std::system(fb_cmd.c_str());
    }

    if (!session->capture.init(session->config.display)) {
        return FALSE;
    }

    freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, static_cast<UINT32>(session->capture.width()));
    freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, static_cast<UINT32>(session->capture.height()));
    freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32);
    return TRUE;
}

BOOL on_suppress_output(rdpContext* context, BYTE allow, const RECTANGLE_16*) {
    auto* session = get_session(context);
    if (session) {
        session->output_suppressed = (allow == 0);
        std::cout << "[rdp] Output " << (allow ? "resumed" : "suppressed (minimized)") << "\n";
    }
    return TRUE;
}

BOOL on_peer_activate(freerdp_peer* client) {
    auto* session = get_session(client->context);
    session->activated = true;
    // If user has 2FA enabled, hold streaming/input briefly while btrdp-2fa-gate
    // maps fullscreen so zero desktop frames or shortcuts leak on reconnect.
    if (!session->username.empty() && std::filesystem::exists("/usr/local/bin/btrdp-2fa-gate")) {
        auto tfa = load_user_2fa(session->username);
        if (tfa.enabled && !tfa.factors.empty()) {
            session->gate_pending = true;
            std::string user = session->username;
            std::string dpy = session->config.display;
            std::thread([session, user, dpy]() {
                pid_t pid = fork();
                if (pid == 0) {
                    struct passwd* pw = getpwnam(user.c_str());
                    if (pw && geteuid() == 0) {
                        (void)setgid(pw->pw_gid);
                        (void)setuid(pw->pw_uid);
                        setenv("USER", pw->pw_name, 1);
                        setenv("HOME", pw->pw_dir, 1);
                    }
                    setenv("DISPLAY", dpy.c_str(), 1);
                    execl("/usr/local/bin/btrdp-2fa-gate", "btrdp-2fa-gate", nullptr);
                    _exit(1);
                }
                // Give btrdp-2fa-gate 350ms to map fullscreen and grab input before streaming.
                std::this_thread::sleep_for(std::chrono::milliseconds(350));
                session->gate_pending = false;
                if (pid > 0) {
                    int st = 0;
                    waitpid(pid, &st, 0);
                    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
                        std::cerr << "[2fa] Reconnect 2FA gate failed/cancelled — closing session\n";
                        session->active = false;
                    }
                }
            }).detach();
        }
    }

    if (!session->active) {
        session->active = true;
        session->clipboard.start(session->vcm, client->context, session->config.display);
        session->audio.start(session->vcm, client->context);
        session->render_thread = std::thread(render_loop, session);
    }
    return TRUE;
}

BOOL on_mouse_event(rdpInput* input, UINT16 flags, UINT16 x, UINT16 y) {
    auto* session = get_session(input->context);
    if (!session || session->gate_pending) return TRUE;
    if (session->gate_locked) {
        int32_t mx = session->gate_mon_x;
        int32_t my = session->gate_mon_y;
        int32_t mw = session->gate_mon_w;
        int32_t mh = session->gate_mon_h;
        if (mw > 0 && mh > 0 && (x < mx || x >= mx + mw || y < my || y >= my + mh)) {
            return TRUE;
        }
    }
    Display* dpy = session->capture.display();
    if (!dpy) return TRUE;

    if (flags & PTR_FLAGS_MOVE) {
        XTestFakeMotionEvent(dpy, -1, x, y, CurrentTime);
    }
    if (flags & PTR_FLAGS_BUTTON1) {
        XTestFakeButtonEvent(dpy, 1, (flags & PTR_FLAGS_DOWN) ? True : False, CurrentTime);
    }
    if (flags & PTR_FLAGS_BUTTON2) {
        XTestFakeButtonEvent(dpy, 3, (flags & PTR_FLAGS_DOWN) ? True : False, CurrentTime);
    }
    if (flags & PTR_FLAGS_BUTTON3) {
        XTestFakeButtonEvent(dpy, 2, (flags & PTR_FLAGS_DOWN) ? True : False, CurrentTime);
    }
    if (flags & PTR_FLAGS_WHEEL) {
        int btn = (flags & PTR_FLAGS_WHEEL_NEGATIVE) ? 5 : 4;
        XTestFakeButtonEvent(dpy, btn, True, CurrentTime);
        XTestFakeButtonEvent(dpy, btn, False, CurrentTime);
    }
    XFlush(dpy);
    return TRUE;
}

BOOL on_keyboard_event(rdpInput* input, UINT16 flags, UINT8 code) {
    auto* session = get_session(input->context);
    if (!session || session->gate_pending) return TRUE;
    Display* dpy = session->capture.display();
    if (!dpy) return TRUE;

    bool is_down = !(flags & KBD_FLAGS_RELEASE);
    bool is_ext = (flags & KBD_FLAGS_EXTENDED) != 0;

    // Map extended RDP scancodes via XKeysymToKeycode so they work on both
    // evdev and legacy xfree86 Xorg keymaps (e.g. Up won't trigger PrintScreen).
    unsigned int x11_keycode = static_cast<unsigned int>(code) + 8;
    if (is_ext) {
        KeySym ks = NoSymbol;
        switch (code) {
            case 0x1C: ks = XK_KP_Enter; break;
            case 0x1D: ks = XK_Control_R; break;
            case 0x35: ks = XK_KP_Divide; break;
            case 0x38: ks = XK_Alt_R; break;
            case 0x47: ks = XK_Home; break;
            case 0x48: ks = XK_Up; break;
            case 0x49: ks = XK_Page_Up; break;
            case 0x4B: ks = XK_Left; break;
            case 0x4D: ks = XK_Right; break;
            case 0x4F: ks = XK_End; break;
            case 0x50: ks = XK_Down; break;
            case 0x51: ks = XK_Page_Down; break;
            case 0x52: ks = XK_Insert; break;
            case 0x53: ks = XK_Delete; break;
            case 0x5B: ks = XK_Super_L; break;
            case 0x5C: ks = XK_Super_R; break;
            default: break;
        }
        if (ks != NoSymbol) {
            KeyCode kc = XKeysymToKeycode(dpy, ks);
            if (kc != 0) x11_keycode = kc;
        }
    }

    XTestFakeKeyEvent(dpy, x11_keycode, is_down ? True : False, CurrentTime);
    XFlush(dpy);
    return TRUE;
}

struct ListenerContext {
    ServerConfig* config;
    SessionLauncher* launcher;
};

void handle_peer_thread(freerdp_peer* client, ServerConfig config, SessionLauncher* launcher) {
    auto session = std::make_unique<PeerSession>();
    session->peer = client;
    session->config = config;
    session->launcher = launcher;

    client->ContextSize = sizeof(LinuxRdpContext);
    if (!freerdp_peer_context_new(client)) {
        freerdp_peer_free(client);
        return;
    }
    reinterpret_cast<LinuxRdpContext*>(client->context)->session = session.get();

    rdpSettings* settings = client->context->settings;
    rdpCertificate* cert = freerdp_certificate_new_from_file(config.cert_file.c_str());
    rdpPrivateKey* key = freerdp_key_new_from_file(config.key_file.c_str());
    if (!cert || !key) {
        std::cerr << "[rdp] Failed to load TLS cert/key: "
                  << config.cert_file << " / " << config.key_file << "\n";
        freerdp_certificate_free(cert);
        freerdp_key_free(key);
        freerdp_peer_context_free(client);
        freerdp_peer_free(client);
        return;
    }
    freerdp_settings_set_pointer_len(settings, FreeRDP_RdpServerCertificate, cert, 1);
    freerdp_settings_set_pointer_len(settings, FreeRDP_RdpServerRsaKey, key, 1);
    UINT16 tls_min = (config.tls_min_version == "1.2") ? 0x0303 : 0x0304; // TLS 1.2 vs TLS 1.3
    freerdp_settings_set_uint16(settings, FreeRDP_TLSMinVersion, tls_min);
    freerdp_settings_set_bool(settings, FreeRDP_RdpSecurity, FALSE);
    bool sam_configured = !config.nla_sam_file.empty();
    bool sam_exists = sam_configured && std::filesystem::exists(config.nla_sam_file);
    if (sam_exists) {
        freerdp_settings_set_bool(settings, FreeRDP_TlsSecurity, FALSE);
        freerdp_settings_set_string(settings, FreeRDP_NtlmSamFile, config.nla_sam_file.c_str());
        freerdp_settings_set_bool(settings, FreeRDP_NlaSecurity, TRUE);
        std::cout << "[auth] NLA (CredSSP) ENFORCED using SAM file: " << config.nla_sam_file << "\n";
    } else if (sam_configured) {
        // Fail closed: never allow unauthenticated login when NLA SAM is configured but missing.
        std::cerr << "[auth] Refusing connection: NLA SAM file missing (" << config.nla_sam_file
                  << "). Run: btrdp set-password <username>\n";
        freerdp_peer_context_free(client);
        freerdp_peer_free(client);
        return;
    } else {
        freerdp_settings_set_bool(settings, FreeRDP_TlsSecurity, TRUE);
        freerdp_settings_set_bool(settings, FreeRDP_NlaSecurity, FALSE);
    }
    freerdp_settings_set_bool(settings, FreeRDP_ExtSecurity, FALSE);
    freerdp_settings_set_bool(settings, FreeRDP_RdstlsSecurity, FALSE);
    freerdp_settings_set_bool(settings, FreeRDP_SupportDynamicChannels, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_SupportDisplayControl, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_SupportMonitorLayoutPdu, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_SupportGraphicsPipeline, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_RedirectClipboard, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_AudioPlayback, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_GfxH264, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444, FALSE);
    freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444v2, FALSE);
    freerdp_settings_set_bool(settings, FreeRDP_DesktopResize, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_SurfaceCommandsEnabled, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_FrameMarkerCommandEnabled, TRUE);

    session->vcm = WTSOpenServerA(reinterpret_cast<LPSTR>(client->context));
    client->PostConnect = on_peer_post_connect;
    client->Activate = on_peer_activate;
    client->context->update->SuppressOutput = on_suppress_output;
    client->context->input->MouseEvent = on_mouse_event;
    client->context->input->KeyboardEvent = on_keyboard_event;

    if (!client->Initialize(client)) {
        std::cerr << "[rdp] Peer initialization failed\n";
    } else {
        std::cout << "[rdp] Client connected\n";
        HANDLE handles[64]{};
        while (true) {
            DWORD count = client->GetEventHandles(client, handles, 63);
            if (count == 0) break;
            HANDLE vcm_handle = WTSVirtualChannelManagerGetEventHandle(session->vcm);
            if (vcm_handle) {
                handles[count++] = vcm_handle;
            }
            if (WaitForMultipleObjects(count, handles, FALSE, 100) == WAIT_FAILED) break;
            if (!client->CheckFileDescriptor(client)) break;
            {
                std::lock_guard<std::mutex> lock(session->gfx_mutex);
                if (!WTSVirtualChannelManagerCheckFileDescriptorEx(session->vcm, session->activated ? TRUE : FALSE)) break;
            }

            if (session->activated && !session->rdpgfx &&
                WTSVirtualChannelManagerGetDrdynvcState(session->vcm) == DRDYNVC_STATE_READY) {
                session->rdpgfx = rdpgfx_server_context_new(session->vcm);
                if (session->rdpgfx) {
                    session->rdpgfx->rdpcontext = client->context;
                    session->rdpgfx->custom = session.get();
                    session->rdpgfx->CapsAdvertise = on_rdpgfx_caps_advertise;
                    session->rdpgfx->FrameAcknowledge = on_rdpgfx_frame_ack;
                    if (session->rdpgfx->Open(session->rdpgfx)) {
                        std::cout << "[rdp] MS-RDPEGFX channel opened, waiting for client CapsAdvertise...\n";
                    } else {
                        std::cerr << "[rdp] Failed to open MS-RDPEGFX channel\n";
                    }
                }
                session->disp = disp_server_context_new(session->vcm);
                if (session->disp) {
                    session->disp->rdpcontext = client->context;
                    session->disp->custom = session.get();
                    session->disp->MaxNumMonitors = 16;
                    session->disp->MaxMonitorAreaFactorA = 8;
                    session->disp->MaxMonitorAreaFactorB = 8;
                    session->disp->DispMonitorLayout = on_disp_monitor_layout;
                    if (session->disp->Open(session->disp) == CHANNEL_RC_OK) {
                        std::cout << "[rdp] DISP dynamic/multi-monitor resize channel opened\n";
                    }
                }
            }
        }
    }

    session->active = false;
    if (session->render_thread.joinable()) {
        session->render_thread.join();
    }
    session->clipboard.stop();
    session->audio.stop();
    if (session->disp) {
        session->disp->Close(session->disp);
        disp_server_context_free(session->disp);
        session->disp = nullptr;
    }
    if (session->rdpgfx) {
        session->rdpgfx->Close(session->rdpgfx);
        rdpgfx_server_context_free(session->rdpgfx);
        session->rdpgfx = nullptr;
    }

    client->Close(client);
    if (session->vcm) {
        WTSCloseServer(session->vcm);
        session->vcm = nullptr;
    }
    freerdp_peer_context_free(client);
    freerdp_peer_free(client);
    std::cout << "[rdp] Client disconnected\n";
}

BOOL on_peer_accepted(freerdp_listener* listener, freerdp_peer* client) {
    auto* lctx = static_cast<ListenerContext*>(listener->info);
    std::thread(handle_peer_thread, client, *lctx->config, lctx->launcher).detach();
    return TRUE;
}

} // namespace

RdpServer::RdpServer(ServerConfig config, SessionLauncher* launcher)
    : config_(std::move(config)), launcher_(launcher) {}

RdpServer::~RdpServer() {
    stop();
}

bool RdpServer::run() {
    WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi());

    freerdp_listener* listener = freerdp_listener_new();
    if (!listener) {
        std::cerr << "[rdp] Failed to create FreeRDP listener\n";
        return false;
    }

    ListenerContext lctx{&config_, launcher_};
    listener->info = &lctx;
    listener->PeerAccepted = on_peer_accepted;

    if (!listener->Open(listener, config_.bind_address.c_str(), config_.port)) {
        std::cerr << "[rdp] Failed to bind " << config_.bind_address
                  << ":" << config_.port << "\n";
        freerdp_listener_free(listener);
        return false;
    }

    std::cout << "[rdp] LinuxRDP listening on " << config_.bind_address
              << ":" << config_.port << " (MS-RDPEGFX + adaptive AVC420/reconstruction)\n";

    running_ = true;
    HANDLE handles[32]{};
    while (running_) {
        DWORD count = listener->GetEventHandles(listener, handles, 32);
        if (count == 0) break;
        WaitForMultipleObjects(count, handles, FALSE, 100);
        if (!listener->CheckFileDescriptor(listener)) {
            break;
        }
    }

    listener->Close(listener);
    freerdp_listener_free(listener);
    return true;
}

void RdpServer::stop() {
    running_ = false;
}

} // namespace linuxrdp
