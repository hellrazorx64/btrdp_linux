#include "channels/audio.hpp"

#include <chrono>
#include <cstdio>
#include <iostream>
#include <vector>

namespace linuxrdp {

AudioChannel::~AudioChannel() {
    stop();
}

bool AudioChannel::start(HANDLE vcm, rdpContext* rdp_ctx) {
    ctx_ = rdpsnd_server_context_new(vcm);
    if (!ctx_) return false;

    pcm_format_.wFormatTag = WAVE_FORMAT_PCM;
    pcm_format_.nChannels = 2;
    pcm_format_.nSamplesPerSec = 44100;
    pcm_format_.wBitsPerSample = 16;
    pcm_format_.nBlockAlign = 4;
    pcm_format_.nAvgBytesPerSec = 44100 * 4;
    pcm_format_.cbSize = 0;
    pcm_format_.data = nullptr;

    ctx_->rdpcontext = rdp_ctx;
    ctx_->data = this;
    ctx_->server_formats = &pcm_format_;
    ctx_->num_server_formats = 1;
    ctx_->src_format = &pcm_format_;
    ctx_->Activated = on_activated;

    if (ctx_->Initialize(ctx_, TRUE) != CHANNEL_RC_OK) {
        rdpsnd_server_context_free(ctx_);
        ctx_ = nullptr;
        return false;
    }

    std::cout << "[rdpsnd] Audio channel initialized (44.1kHz 16-bit stereo PCM)\n";
    return true;
}

void AudioChannel::stop() {
    running_ = false;
    if (audio_thread_.joinable()) {
        audio_thread_.join();
    }
    if (ctx_) {
        ctx_->Stop(ctx_);
        ctx_->server_formats = nullptr;
        ctx_->num_server_formats = 0;
        ctx_->src_format = nullptr;
        rdpsnd_server_context_free(ctx_);
        ctx_ = nullptr;
    }
}

void AudioChannel::on_activated(RdpsndServerContext* ctx) {
    auto* self = static_cast<AudioChannel*>(ctx->data);
    if (!self || self->running_) return;

    // Select the first PCM format the client supports.
    for (size_t i = 0; i < ctx->num_client_formats; ++i) {
        if (ctx->client_formats[i].wFormatTag == WAVE_FORMAT_PCM) {
            ctx->SelectFormat(ctx, static_cast<UINT16>(i));
            self->running_ = true;
            self->audio_thread_ = std::thread(&AudioChannel::stream_loop, self);
            std::cout << "[rdpsnd] Audio stream activated\n";
            return;
        }
    }
}

void AudioChannel::stream_loop() {
    FILE* pipe = popen(
        "parec --format=s16le --rate=44100 --channels=2 --latency-msec=20 2>/dev/null",
        "r");
    if (!pipe) {
        std::cerr << "[rdpsnd] Could not start parec for audio capture\n";
        return;
    }

    constexpr size_t kFramesPerChunk = 882; // 20ms @ 44.1kHz
    std::vector<uint8_t> buf(kFramesPerChunk * 4);
    uint16_t timestamp = 0;

    while (running_) {
        size_t n = std::fread(buf.data(), 1, buf.size(), pipe);
        if (n == 0) break;
        size_t frames = n / 4;
        if (frames > 0 && ctx_) {
            ctx_->SendSamples(ctx_, buf.data(), frames, timestamp);
            timestamp = static_cast<uint16_t>(timestamp + 20);
        }
    }

    pclose(pipe);
}

} // namespace linuxrdp
