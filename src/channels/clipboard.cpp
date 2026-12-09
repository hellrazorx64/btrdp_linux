#include "channels/clipboard.hpp"

#include <freerdp/utils/cliprdr_utils.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <vector>

namespace linuxrdp {

namespace {

std::string utf16le_to_utf8(const uint8_t* data, size_t bytes) {
    std::string out;
    out.reserve(bytes / 2);
    for (size_t i = 0; i + 1 < bytes; i += 2) {
        uint16_t ch = static_cast<uint16_t>(data[i]) | (static_cast<uint16_t>(data[i + 1]) << 8);
        if (ch == 0) break;
        if (ch == '\r') continue; // Normalize Windows CRLF -> Unix LF for clean terminal pastes
        if (ch < 0x80) {
            out.push_back(static_cast<char>(ch));
        } else if (ch < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (ch >> 6)));
            out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (ch >> 12)));
            out.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
        }
    }
    return out;
}

std::vector<uint8_t> utf8_to_utf16le(const std::string& utf8) {
    std::vector<uint8_t> out;
    out.reserve((utf8.size() + 1) * 2);
    size_t i = 0;
    while (i < utf8.size()) {
        uint32_t cp = 0;
        uint8_t c = static_cast<uint8_t>(utf8[i]);
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < utf8.size()) {
            cp = ((c & 0x1F) << 6) | (static_cast<uint8_t>(utf8[i + 1]) & 0x3F);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < utf8.size()) {
            cp = ((c & 0x0F) << 12) |
                 ((static_cast<uint8_t>(utf8[i + 1]) & 0x3F) << 6) |
                 (static_cast<uint8_t>(utf8[i + 2]) & 0x3F);
            i += 3;
        } else {
            i += 1;
            continue;
        }
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<uint8_t>(cp & 0xFF));
            out.push_back(static_cast<uint8_t>((cp >> 8) & 0xFF));
        }
    }
    out.push_back(0);
    out.push_back(0);
    return out;
}

std::string url_decode(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            char hex[3] = {in[i + 1], in[i + 2], 0};
            out.push_back(static_cast<char>(std::strtol(hex, nullptr, 16)));
            i += 2;
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

} // namespace

ClipboardChannel::~ClipboardChannel() {
    stop();
}

bool ClipboardChannel::start(HANDLE vcm, rdpContext* rdp_ctx, const std::string& display) {
    display_ = display;
    ctx_ = cliprdr_server_context_new(vcm);
    if (!ctx_) return false;

    ctx_->rdpcontext = rdp_ctx;
    ctx_->custom = this;
    ctx_->useLongFormatNames = TRUE;
    ctx_->streamFileClipEnabled = TRUE;
    ctx_->fileClipNoFilePaths = TRUE;
    ctx_->ClientCapabilities = on_client_caps;
    ctx_->ClientFormatList = on_client_format_list;
    ctx_->ClientFormatDataRequest = on_client_format_data_request;
    ctx_->ClientFormatDataResponse = on_client_format_data_response;
    ctx_->ClientFileContentsRequest = on_client_file_contents_request;
    ctx_->ClientFileContentsResponse = on_client_file_contents_response;

    if (ctx_->Start(ctx_) != CHANNEL_RC_OK) {
        cliprdr_server_context_free(ctx_);
        ctx_ = nullptr;
        return false;
    }

    CLIPRDR_CAPABILITIES caps{};
    caps.common.msgType = CB_CLIP_CAPS;
    CLIPRDR_GENERAL_CAPABILITY_SET gen{};
    gen.capabilitySetType = CB_CAPSTYPE_GENERAL;
    gen.capabilitySetLength = 12;
    gen.version = CB_CAPS_VERSION_2;
    gen.generalFlags = CB_USE_LONG_FORMAT_NAMES |
                       CB_STREAM_FILECLIP_ENABLED |
                       CB_FILECLIP_NO_FILE_PATHS;
    caps.cCapabilitiesSets = 1;
    caps.capabilitySets = reinterpret_cast<CLIPRDR_CAPABILITY_SET*>(&gen);
    ctx_->ServerCapabilities(ctx_, &caps);

    CLIPRDR_MONITOR_READY ready{};
    ready.common.msgType = CB_MONITOR_READY;
    ctx_->MonitorReady(ctx_, &ready);

    running_ = true;
    watch_thread_ = std::thread(&ClipboardChannel::watch_x11_clipboard, this);
    std::cout << "[cliprdr] Clipboard channel started (bi-directional text + file copy/paste)\n";
    return true;
}

void ClipboardChannel::stop() {
    running_ = false;
    if (watch_thread_.joinable()) {
        watch_thread_.join();
    }
    if (current_out_file_.is_open()) {
        current_out_file_.close();
    }
    if (ctx_) {
        ctx_->Stop(ctx_);
        cliprdr_server_context_free(ctx_);
        ctx_ = nullptr;
    }
}

UINT ClipboardChannel::on_client_caps(CliprdrServerContext*, const CLIPRDR_CAPABILITIES*) {
    return CHANNEL_RC_OK;
}

UINT ClipboardChannel::on_client_format_list(CliprdrServerContext* ctx, const CLIPRDR_FORMAT_LIST* list) {
    auto* self = static_cast<ClipboardChannel*>(ctx->custom);

    CLIPRDR_FORMAT_LIST_RESPONSE resp{};
    resp.common.msgType = CB_FORMAT_LIST_RESPONSE;
    resp.common.msgFlags = CB_RESPONSE_OK;
    ctx->ServerFormatListResponse(ctx, &resp);

    if (!list) return CHANNEL_RC_OK;

    // Reset any in-flight file download whenever Windows copies something new.
    self->downloading_files_ = false;
    if (self->current_out_file_.is_open()) {
        self->current_out_file_.close();
    }

    UINT32 file_fmt_id = 0;
    bool has_text = false;
    for (UINT32 i = 0; i < list->numFormats; ++i) {
        const auto& f = list->formats[i];
        if (f.formatName && std::strcmp(f.formatName, "FileGroupDescriptorW") == 0) {
            file_fmt_id = f.formatId;
        } else if (f.formatId == CF_UNICODETEXT) {
            has_text = true;
        }
    }

    if (file_fmt_id != 0) {
        self->client_file_format_id_ = file_fmt_id;
        self->pending_request_format_ = file_fmt_id;
        CLIPRDR_FORMAT_DATA_REQUEST req{};
        req.common.msgType = CB_FORMAT_DATA_REQUEST;
        req.requestedFormatId = file_fmt_id;
        return ctx->ServerFormatDataRequest(ctx, &req);
    }

    if (has_text) {
        self->pending_request_format_ = CF_UNICODETEXT;
        CLIPRDR_FORMAT_DATA_REQUEST req{};
        req.common.msgType = CB_FORMAT_DATA_REQUEST;
        req.requestedFormatId = CF_UNICODETEXT;
        return ctx->ServerFormatDataRequest(ctx, &req);
    }
    return CHANNEL_RC_OK;
}

UINT ClipboardChannel::on_client_format_data_request(
    CliprdrServerContext* ctx, const CLIPRDR_FORMAT_DATA_REQUEST* req) {

    auto* self = static_cast<ClipboardChannel*>(ctx->custom);
    CLIPRDR_FORMAT_DATA_RESPONSE resp{};
    resp.common.msgType = CB_FORMAT_DATA_RESPONSE;

    if (req && req->requestedFormatId == kServerFileFormatId) {
        std::vector<std::string> files;
        {
            std::lock_guard<std::mutex> lock(self->mutex_);
            files = self->local_files_;
        }
        std::vector<FILEDESCRIPTORW> descs;
        descs.reserve(files.size());
        for (const auto& path : files) {
            std::error_code ec;
            if (!std::filesystem::exists(path, ec)) continue;
            FILEDESCRIPTORW d{};
            d.dwFlags = FD_ATTRIBUTES | FD_FILESIZE;
            if (std::filesystem::is_directory(path, ec)) {
                d.dwFileAttributes = FILE_ATTRIBUTE_DIRECTORY;
            } else {
                d.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
                uint64_t sz = std::filesystem::file_size(path, ec);
                d.nFileSizeLow = static_cast<UINT32>(sz & 0xFFFFFFFFULL);
                d.nFileSizeHigh = static_cast<UINT32>((sz >> 32) & 0xFFFFFFFFULL);
            }
            std::string fname = std::filesystem::path(path).filename().string();
            auto u16 = utf8_to_utf16le(fname);
            size_t max_bytes = sizeof(d.cFileName) - 2;
            std::memcpy(d.cFileName, u16.data(), std::min(u16.size(), max_bytes));
            descs.push_back(d);
        }

        BYTE* out_buf = nullptr;
        UINT32 out_len = 0;
        if (!descs.empty() &&
            cliprdr_serialize_file_list(descs.data(), static_cast<UINT32>(descs.size()), &out_buf, &out_len) == CHANNEL_RC_OK) {
            resp.common.msgFlags = CB_RESPONSE_OK;
            resp.common.dataLen = out_len;
            resp.requestedFormatData = out_buf;
            UINT rc = ctx->ServerFormatDataResponse(ctx, &resp);
            std::free(out_buf);
            return rc;
        }
    } else if (req && req->requestedFormatId == CF_UNICODETEXT) {
        std::string text;
        {
            std::lock_guard<std::mutex> lock(self->mutex_);
            text = self->last_text_;
        }
        auto utf16 = utf8_to_utf16le(text);
        resp.common.msgFlags = CB_RESPONSE_OK;
        resp.common.dataLen = static_cast<UINT32>(utf16.size());
        resp.requestedFormatData = utf16.data();
        return ctx->ServerFormatDataResponse(ctx, &resp);
    }

    resp.common.msgFlags = CB_RESPONSE_FAIL;
    return ctx->ServerFormatDataResponse(ctx, &resp);
}

void ClipboardChannel::request_next_remote_file() {
    while (current_file_idx_ < remote_files_.size()) {
        auto& rf = remote_files_[current_file_idx_];
        if (rf.is_dir) {
            std::error_code ec;
            std::filesystem::create_directories(rf.local_path, ec);
            current_file_idx_++;
            continue;
        }
        downloading_files_ = true;
        awaiting_file_size_ = true;
        CLIPRDR_FILE_CONTENTS_REQUEST req{};
        req.common.msgType = CB_FILECONTENTS_REQUEST;
        req.streamId = next_stream_id_++;
        req.listIndex = static_cast<UINT32>(current_file_idx_);
        req.dwFlags = FILECONTENTS_SIZE;
        req.cbRequested = 8;
        ctx_->ServerFileContentsRequest(ctx_, &req);
        return;
    }

    downloading_files_ = false;
    // All files downloaded — publish them to the X11 clipboard!
    std::vector<std::string> paths;
    paths.reserve(remote_files_.size());
    for (const auto& rf : remote_files_) {
        paths.push_back(rf.local_path);
    }
    if (!paths.empty()) {
        write_x11_file_uris(paths);
        std::cout << "[cliprdr] Staged " << paths.size()
                  << " file(s) from Windows into /tmp/linuxrdp-clip/\n";
    }
}

UINT ClipboardChannel::on_client_format_data_response(
    CliprdrServerContext* ctx, const CLIPRDR_FORMAT_DATA_RESPONSE* resp) {

    auto* self = static_cast<ClipboardChannel*>(ctx->custom);
    if (!resp || !(resp->common.msgFlags & CB_RESPONSE_OK) || !resp->requestedFormatData) {
        return CHANNEL_RC_OK;
    }

    if (self->pending_request_format_ == self->client_file_format_id_ &&
        self->client_file_format_id_ != 0) {
        FILEDESCRIPTORW* files = nullptr;
        UINT32 count = 0;
        if (cliprdr_parse_file_list(resp->requestedFormatData, resp->common.dataLen, &files, &count) == CHANNEL_RC_OK &&
            files && count > 0) {
            std::error_code ec;
            std::filesystem::create_directories("/tmp/linuxrdp-clip", ec);
            self->remote_files_.clear();
            self->current_file_idx_ = 0;
            for (UINT32 i = 0; i < count; ++i) {
                RemoteFile rf{};
                rf.name = utf16le_to_utf8(
                    reinterpret_cast<const uint8_t*>(files[i].cFileName),
                    sizeof(files[i].cFileName));
                std::replace(rf.name.begin(), rf.name.end(), '\\', '/');
                rf.local_path = "/tmp/linuxrdp-clip/" + rf.name;
                rf.is_dir = (files[i].dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                self->remote_files_.push_back(std::move(rf));
            }
            std::free(files);
            self->request_next_remote_file();
        }
        return CHANNEL_RC_OK;
    }

    std::string utf8 = utf16le_to_utf8(resp->requestedFormatData, resp->common.dataLen);
    {
        std::lock_guard<std::mutex> lock(self->mutex_);
        self->last_text_ = utf8;
    }
    self->write_x11_clipboard(utf8);
    std::cout << "[cliprdr] Synced text from Windows (" << utf8.size() << " bytes)\n";
    return CHANNEL_RC_OK;
}

UINT ClipboardChannel::on_client_file_contents_request(
    CliprdrServerContext* ctx, const CLIPRDR_FILE_CONTENTS_REQUEST* req) {

    auto* self = static_cast<ClipboardChannel*>(ctx->custom);
    CLIPRDR_FILE_CONTENTS_RESPONSE resp{};
    resp.common.msgType = CB_FILECONTENTS_RESPONSE;
    resp.streamId = req ? req->streamId : 0;

    std::string path;
    {
        std::lock_guard<std::mutex> lock(self->mutex_);
        if (req && req->listIndex < self->local_files_.size()) {
            path = self->local_files_[req->listIndex];
        }
    }

    if (path.empty()) {
        resp.common.msgFlags = CB_RESPONSE_FAIL;
        return ctx->ServerFileContentsResponse(ctx, &resp);
    }

    if (req->dwFlags & FILECONTENTS_SIZE) {
        std::error_code ec;
        uint64_t sz = std::filesystem::file_size(path, ec);
        if (ec) {
            resp.common.msgFlags = CB_RESPONSE_FAIL;
            return ctx->ServerFileContentsResponse(ctx, &resp);
        }
        resp.common.msgFlags = CB_RESPONSE_OK;
        resp.cbRequested = 8;
        resp.requestedData = reinterpret_cast<const BYTE*>(&sz);
        return ctx->ServerFileContentsResponse(ctx, &resp);
    }

    if (req->dwFlags & FILECONTENTS_RANGE) {
        uint64_t offset = (static_cast<uint64_t>(req->nPositionHigh) << 32) | req->nPositionLow;
        std::ifstream in(path, std::ios::binary);
        if (!in.is_open()) {
            resp.common.msgFlags = CB_RESPONSE_FAIL;
            return ctx->ServerFileContentsResponse(ctx, &resp);
        }
        in.seekg(static_cast<std::streamoff>(offset));
        std::vector<uint8_t> chunk(req->cbRequested);
        in.read(reinterpret_cast<char*>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
        auto got = static_cast<UINT32>(in.gcount());
        resp.common.msgFlags = CB_RESPONSE_OK;
        resp.cbRequested = got;
        resp.requestedData = chunk.data();
        return ctx->ServerFileContentsResponse(ctx, &resp);
    }

    resp.common.msgFlags = CB_RESPONSE_FAIL;
    return ctx->ServerFileContentsResponse(ctx, &resp);
}

UINT ClipboardChannel::on_client_file_contents_response(
    CliprdrServerContext* ctx, const CLIPRDR_FILE_CONTENTS_RESPONSE* resp) {

    auto* self = static_cast<ClipboardChannel*>(ctx->custom);
    if (!resp || !(resp->common.msgFlags & CB_RESPONSE_OK) ||
        self->current_file_idx_ >= self->remote_files_.size()) {
        self->downloading_files_ = false;
        if (self->current_out_file_.is_open()) {
            self->current_out_file_.close();
        }
        return CHANNEL_RC_OK;
    }

    auto& rf = self->remote_files_[self->current_file_idx_];

    if (self->awaiting_file_size_) {
        if (resp->cbRequested >= 8 && resp->requestedData) {
            std::memcpy(&rf.size, resp->requestedData, 8);
        }
        self->awaiting_file_size_ = false;
        rf.offset = 0;

        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(rf.local_path).parent_path(), ec);
        self->current_out_file_.open(rf.local_path, std::ios::binary | std::ios::trunc);
        if (!self->current_out_file_.is_open() || rf.size == 0) {
            self->current_out_file_.close();
            self->current_file_idx_++;
            self->request_next_remote_file();
            return CHANNEL_RC_OK;
        }
    } else {
        if (resp->cbRequested > 0 && resp->requestedData && self->current_out_file_.is_open()) {
            self->current_out_file_.write(
                reinterpret_cast<const char*>(resp->requestedData),
                static_cast<std::streamsize>(resp->cbRequested));
            rf.offset += resp->cbRequested;
        }
        if (rf.offset >= rf.size || resp->cbRequested == 0) {
            self->current_out_file_.close();
            self->current_file_idx_++;
            self->request_next_remote_file();
            return CHANNEL_RC_OK;
        }
    }

    // Keep each FILECONTENTS_RANGE chunk <= 1400 bytes so it fits inside a single
    // 1600-byte RDP static virtual channel packet without triggering FreeRDP 3 SVC fragmentation.
    constexpr uint64_t kChunkSize = 1400;
    uint32_t to_read = static_cast<uint32_t>(std::min<uint64_t>(kChunkSize, rf.size - rf.offset));
    CLIPRDR_FILE_CONTENTS_REQUEST req{};
    req.common.msgType = CB_FILECONTENTS_REQUEST;
    req.streamId = self->next_stream_id_++;
    req.listIndex = static_cast<UINT32>(self->current_file_idx_);
    req.dwFlags = FILECONTENTS_RANGE;
    req.nPositionLow = static_cast<UINT32>(rf.offset & 0xFFFFFFFFULL);
    req.nPositionHigh = static_cast<UINT32>((rf.offset >> 32) & 0xFFFFFFFFULL);
    req.cbRequested = to_read;
    UINT rc = ctx->ServerFileContentsRequest(ctx, &req);
    if (rc != CHANNEL_RC_OK) {
        std::cerr << "[cliprdr] ServerFileContentsRequest failed (rc=" << rc << "), aborting file transfer\n";
        self->downloading_files_ = false;
        if (self->current_out_file_.is_open()) self->current_out_file_.close();
    }
    return CHANNEL_RC_OK;
}

std::string ClipboardChannel::read_x11_clipboard() const {
    std::string cmd = display_.empty()
                          ? "xsel --clipboard --output 2>/dev/null"
                          : "DISPLAY=" + display_ + " xsel --clipboard --output 2>/dev/null";
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) return {};
    std::string result;
    char buf[1024];
    while (size_t n = std::fread(buf, 1, sizeof(buf), pipe)) {
        result.append(buf, n);
        if (result.size() > 1024 * 1024) break;
    }
    pclose(pipe);
    return result;
}

std::vector<std::string> ClipboardChannel::read_x11_file_uris() const {
    std::string cmd = display_.empty()
                          ? "xclip -selection clipboard -t text/uri-list -o 2>/dev/null"
                          : "DISPLAY=" + display_ + " xclip -selection clipboard -t text/uri-list -o 2>/dev/null";
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) return {};
    std::string raw;
    char buf[1024];
    while (size_t n = std::fread(buf, 1, sizeof(buf), pipe)) {
        raw.append(buf, n);
    }
    pclose(pipe);

    std::vector<std::string> paths;
    std::istringstream iss(raw);
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.rfind("file://", 0) == 0) {
            std::string p = url_decode(line.substr(7));
            if (std::filesystem::exists(p)) {
                paths.push_back(p);
            }
        }
    }
    return paths;
}

void ClipboardChannel::write_x11_clipboard(const std::string& utf8) const {
    std::string cmd = display_.empty()
                          ? "xsel --clipboard --input >/dev/null 2>&1"
                          : "DISPLAY=" + display_ + " xsel --clipboard --input >/dev/null 2>&1";
    FILE* pipe = popen(cmd.c_str(), "w");
    if (!pipe) return;
    std::fwrite(utf8.data(), 1, utf8.size(), pipe);
    pclose(pipe);
}

void ClipboardChannel::write_x11_file_uris(const std::vector<std::string>& paths) const {
    std::ostringstream oss;
    for (const auto& p : paths) {
        oss << "file://" << p << "\r\n";
    }
    std::string payload = oss.str();
    std::string cmd = display_.empty()
                          ? "xclip -selection clipboard -t text/uri-list -i >/dev/null 2>&1"
                          : "DISPLAY=" + display_ + " xclip -selection clipboard -t text/uri-list -i >/dev/null 2>&1";
    FILE* pipe = popen(cmd.c_str(), "w");
    if (!pipe) return;
    std::fwrite(payload.data(), 1, payload.size(), pipe);
    pclose(pipe);
}

void ClipboardChannel::watch_x11_clipboard() {
    while (running_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(450));
        if (!running_ || !ctx_) break;
        if (downloading_files_) continue;

        // Check for copied files first (text/uri-list).
        auto uris = read_x11_file_uris();
        if (!uris.empty()) {
            std::string sig;
            for (const auto& u : uris) sig += u + "\n";
            bool changed = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (sig != last_uri_sig_) {
                    last_uri_sig_ = sig;
                    local_files_ = uris;
                    changed = true;
                }
            }
            if (changed) {
                char fmt_name[] = "FileGroupDescriptorW";
                CLIPRDR_FORMAT fmt{};
                fmt.formatId = kServerFileFormatId;
                fmt.formatName = fmt_name;
                CLIPRDR_FORMAT_LIST list{};
                list.common.msgType = CB_FORMAT_LIST;
                list.numFormats = 1;
                list.formats = &fmt;
                ctx_->ServerFormatList(ctx_, &list);
                continue;
            }
        }

        // Otherwise check text clipboard.
        std::string current = read_x11_clipboard();
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!current.empty() && current != last_text_) {
                last_text_ = current;
                changed = true;
            }
        }
        if (changed) {
            CLIPRDR_FORMAT fmt{};
            fmt.formatId = CF_UNICODETEXT;
            CLIPRDR_FORMAT_LIST list{};
            list.common.msgType = CB_FORMAT_LIST;
            list.numFormats = 1;
            list.formats = &fmt;
            ctx_->ServerFormatList(ctx_, &list);
        }
    }
}

} // namespace linuxrdp
