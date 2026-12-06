#pragma once

#include <freerdp/server/rdpsnd.h>
#include <atomic>
#include <thread>

namespace linuxrdp {

class AudioChannel {
public:
    AudioChannel() = default;
    ~AudioChannel();

    bool start(HANDLE vcm, rdpContext* rdp_ctx);
    void stop();

private:
    static void on_activated(RdpsndServerContext* ctx);
    void stream_loop();

    RdpsndServerContext* ctx_ = nullptr;
    AUDIO_FORMAT pcm_format_{};
    std::atomic<bool> running_{false};
    std::thread audio_thread_;
};

} // namespace linuxrdp
