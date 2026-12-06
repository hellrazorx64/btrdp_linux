#pragma once

#include <freerdp/server/cliprdr.h>
#include <atomic>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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
    static UINT on_client_file_contents_request(CliprdrServerContext* ctx, const CLIPRDR_FILE_CONTENTS_REQUEST* req);
    static UINT on_client_file_contents_response(CliprdrServerContext* ctx, const CLIPRDR_FILE_CONTENTS_RESPONSE* resp);

    void watch_x11_clipboard();
    std::string read_x11_clipboard() const;
    std::vector<std::string> read_x11_file_uris() const;
    void write_x11_clipboard(const std::string& utf8) const;
    void write_x11_file_uris(const std::vector<std::string>& paths) const;

    void request_next_remote_file();

    struct RemoteFile {
        std::string name;
        std::string local_path;
        uint64_t size = 0;
        uint64_t offset = 0;
        bool is_dir = false;
    };

    static constexpr UINT32 kServerFileFormatId = 0xC001;

    CliprdrServerContext* ctx_ = nullptr;
    std::string display_;
    std::atomic<bool> running_{false};
    std::atomic<bool> downloading_files_{false};
    std::thread watch_thread_;
    std::mutex mutex_;

    // Text clipboard state
    std::string last_text_;

    // Local -> Windows file clipboard state
    std::vector<std::string> local_files_;
    std::string last_uri_sig_;

    // Windows -> Linux file clipboard state
    UINT32 pending_request_format_ = 0;
    UINT32 client_file_format_id_ = 0;
    std::vector<RemoteFile> remote_files_;
    size_t current_file_idx_ = 0;
    bool awaiting_file_size_ = false;
    UINT32 next_stream_id_ = 1;
    std::ofstream current_out_file_;
};

} // namespace linuxrdp
