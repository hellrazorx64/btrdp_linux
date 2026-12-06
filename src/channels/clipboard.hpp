#pragma once

#include <freerdp/server/cliprdr.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace linuxrdp {

class ClipboardChannel {
public:
    ClipboardChannel() = default;
    ~ClipboardChannel();

    bool start(HANDLE vcm, rdpContext* rdp_ctx, const std::string& display);
    void stop();

private:
    static UINT on_client_caps(CliprdrServerContext* ctx, const CLIPRDR_CAPABILITIES* caps);
    static UINT on_client_format_list(CliprdrServerContext* ctx, const CLIPRDR_FORMAT_LIST* list);
    static UINT on_client_format_data_request(CliprdrServerContext* ctx, const CLIPRDR_FORMAT_DATA_REQUEST* req);
    static UINT on_client_format_data_response(CliprdrServerContext* ctx, const CLIPRDR_FORMAT_DATA_RESPONSE* resp);

    void watch_x11_clipboard();
    std::string read_x11_clipboard() const;
    void write_x11_clipboard(const std::string& utf8) const;

    CliprdrServerContext* ctx_ = nullptr;
    std::string display_;
    std::atomic<bool> running_{false};
    std::thread watch_thread_;
    std::mutex mutex_;
    std::string last_text_;
};

} // namespace linuxrdp
