#include "channels/clipboard.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <vector>

namespace linuxrdp {

namespace {

std::string utf16le_to_utf8(const uint8_t* data, size_t bytes) {
    std::string out;
    out.reserve(bytes / 2);
    for (size_t i = 0; i + 1 < bytes; i += 2) {
        uint16_t ch = static_cast<uint16_t>(data[i]) | (static_cast<uint16_t>(data[i + 1]) << 8);
        if (ch == 0) break;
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
    ctx_->ClientCapabilities = on_client_caps;
    ctx_->ClientFormatList = on_client_format_list;
    ctx_->ClientFormatDataRequest = on_client_format_data_request;
    ctx_->ClientFormatDataResponse = on_client_format_data_response;

    if (ctx_->Start(ctx_) != CHANNEL_RC_OK) {
        cliprdr_server_context_free(ctx_);
        ctx_ = nullptr;
        return false;
    }

    // MS-RDPECLIP requires the server to send ServerCapabilities + MonitorReady
    // before Windows mstsc.exe will send ClientCapabilities or ClientFormatList.
    CLIPRDR_CAPABILITIES caps{};
    caps.common.msgType = CB_CLIP_CAPS;
    CLIPRDR_GENERAL_CAPABILITY_SET gen{};
    gen.capabilitySetType = CB_CAPSTYPE_GENERAL;
    gen.capabilitySetLength = 12;
    gen.version = CB_CAPS_VERSION_2;
    gen.generalFlags = CB_USE_LONG_FORMAT_NAMES;
    caps.cCapabilitiesSets = 1;
    caps.capabilitySets = reinterpret_cast<CLIPRDR_CAPABILITY_SET*>(&gen);
    ctx_->ServerCapabilities(ctx_, &caps);

    CLIPRDR_MONITOR_READY ready{};
    ready.common.msgType = CB_MONITOR_READY;
    ctx_->MonitorReady(ctx_, &ready);

    running_ = true;
    watch_thread_ = std::thread(&ClipboardChannel::watch_x11_clipboard, this);
    std::cout << "[cliprdr] Clipboard channel started (ServerCapabilities + MonitorReady sent)\n";
    return true;
}

void ClipboardChannel::stop() {
    running_ = false;
    if (watch_thread_.joinable()) {
        watch_thread_.join();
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
    CLIPRDR_FORMAT_LIST_RESPONSE resp{};
    resp.common.msgType = CB_FORMAT_LIST_RESPONSE;
    resp.common.msgFlags = CB_RESPONSE_OK;
    ctx->ServerFormatListResponse(ctx, &resp);

    if (!list) return CHANNEL_RC_OK;
    for (UINT32 i = 0; i < list->numFormats; ++i) {
        if (list->formats[i].formatId == CF_UNICODETEXT) {
            CLIPRDR_FORMAT_DATA_REQUEST req{};
            req.common.msgType = CB_FORMAT_DATA_REQUEST;
            req.requestedFormatId = CF_UNICODETEXT;
            return ctx->ServerFormatDataRequest(ctx, &req);
        }
    }
    return CHANNEL_RC_OK;
}

UINT ClipboardChannel::on_client_format_data_request(
    CliprdrServerContext* ctx, const CLIPRDR_FORMAT_DATA_REQUEST* req) {

    auto* self = static_cast<ClipboardChannel*>(ctx->custom);
    CLIPRDR_FORMAT_DATA_RESPONSE resp{};
    resp.common.msgType = CB_FORMAT_DATA_RESPONSE;
    if (req && req->requestedFormatId == CF_UNICODETEXT) {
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

UINT ClipboardChannel::on_client_format_data_response(
    CliprdrServerContext* ctx, const CLIPRDR_FORMAT_DATA_RESPONSE* resp) {

    auto* self = static_cast<ClipboardChannel*>(ctx->custom);
    if (!resp || !(resp->common.msgFlags & CB_RESPONSE_OK) || !resp->requestedFormatData) {
        return CHANNEL_RC_OK;
    }
    std::string utf8 = utf16le_to_utf8(resp->requestedFormatData, resp->common.dataLen);
    {
        std::lock_guard<std::mutex> lock(self->mutex_);
        self->last_text_ = utf8;
    }
    self->write_x11_clipboard(utf8);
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

void ClipboardChannel::write_x11_clipboard(const std::string& utf8) const {
    std::string cmd = display_.empty()
                          ? "xsel --clipboard --input 2>/dev/null"
                          : "DISPLAY=" + display_ + " xsel --clipboard --input 2>/dev/null";
    FILE* pipe = popen(cmd.c_str(), "w");
    if (!pipe) return;
    std::fwrite(utf8.data(), 1, utf8.size(), pipe);
    pclose(pipe);
}

void ClipboardChannel::watch_x11_clipboard() {
    while (running_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        if (!running_ || !ctx_) break;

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
