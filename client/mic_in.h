// Client microphone: captures Farstation's default microphone (the desktop user's PipeWire) while the
// workstation's virtual microphone is in use (the host's MIC on=1), as 10 ms mono Opus packets.
#pragma once

#include "../common/farpoint_proto.h"

#include <opus/opus.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/result.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace fp {

class MicIn {
public:
    // One encoded 10 ms packet and its sequence number (on the PipeWire thread).
    using OnPacket = std::function<void(const uint8_t* opus, size_t len, uint32_t seq)>;

    ~MicIn() { stop(); }

    bool start(const std::string& runtime_dir, OnPacket on_packet, std::string* err) {
        static std::once_flag once;
        std::call_once(once, [] { pw_init(nullptr, nullptr); });
        on_packet_ = std::move(on_packet);
        int e = 0;
        enc_ = opus_encoder_create(AUDIO_RATE, MIC_CHANNELS, OPUS_APPLICATION_VOIP, &e);
        if (!enc_) return fail(err, "Opus encoder");
        opus_encoder_ctl(enc_, OPUS_SET_BITRATE(64000));
        opus_encoder_ctl(enc_, OPUS_SET_INBAND_FEC(1));        // a lost packet is recovered from the next
        opus_encoder_ctl(enc_, OPUS_SET_PACKET_LOSS_PERC(2));
        loop_ = pw_thread_loop_new("farpoint-mic", nullptr);
        if (!loop_) return fail(err, "PipeWire thread loop");
        std::string remote = runtime_dir + "/pipewire-0";
        char latency[32];
        std::snprintf(latency, sizeof latency, "%d/%d", MIC_FRAME, AUDIO_RATE);
        pw_properties* props = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Communication",
            PW_KEY_NODE_NAME, "farpoint-mic-capture", PW_KEY_NODE_DESCRIPTION, "Farpoint (microphone to the workstation)",
            PW_KEY_APP_NAME, "Farpoint", PW_KEY_NODE_LATENCY, latency, PW_KEY_REMOTE_NAME, remote.c_str(), nullptr);
        static const pw_stream_events events = [] {
            pw_stream_events ev{};
            ev.version = PW_VERSION_STREAM_EVENTS;
            ev.process = &MicIn::on_process;
            return ev;
        }();
        pw_thread_loop_lock(loop_);
        stream_ = pw_stream_new_simple(pw_thread_loop_get_loop(loop_), "farpoint-mic-capture", props, &events, this);
        if (!stream_) {
            pw_thread_loop_unlock(loop_);
            return fail(err, "PipeWire stream (is the desktop's PipeWire at " + remote + "?)");
        }
        uint8_t buf[1024];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
        spa_audio_info_raw info{};
        info.format = SPA_AUDIO_FORMAT_F32;
        info.rate = AUDIO_RATE;
        info.channels = MIC_CHANNELS;
        info.position[0] = SPA_AUDIO_CHANNEL_MONO;
        const spa_pod* params[1] = {spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info)};
        int r = pw_stream_connect(stream_, PW_DIRECTION_INPUT, PW_ID_ANY,
                                  pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS), params, 1);
        pw_thread_loop_unlock(loop_);
        if (r < 0) return fail(err, std::string("connect microphone: ") + spa_strerror(r));
        if (pw_thread_loop_start(loop_) < 0) return fail(err, "start PipeWire thread loop");
        return true;
    }

    void stop() {
        if (loop_) pw_thread_loop_stop(loop_);
        if (stream_) { pw_stream_destroy(stream_); stream_ = nullptr; }
        if (loop_) { pw_thread_loop_destroy(loop_); loop_ = nullptr; }
        if (enc_) { opus_encoder_destroy(enc_); enc_ = nullptr; }
    }

    std::atomic<uint64_t> packets{0};   // per second (the caller resets)
    std::atomic<float> peak{0};         // loudest sample in the last second (shows a live microphone)

private:
    static bool fail(std::string* err, const std::string& what) {
        if (err) *err = what;
        return false;
    }

    static void on_process(void* data) {
        auto* self = static_cast<MicIn*>(data);
        pw_buffer* b = pw_stream_dequeue_buffer(self->stream_);
        if (!b) return;
        spa_data& d = b->buffer->datas[0];
        if (d.data && d.chunk) {
            uint32_t offset = std::min(d.chunk->offset, d.maxsize);
            uint32_t size = std::min(d.chunk->size, d.maxsize - offset);
            self->take(static_cast<const float*>(static_cast<const void*>(static_cast<uint8_t*>(d.data) + offset)),
                       size / sizeof(float));
        }
        pw_stream_queue_buffer(self->stream_, b);
    }

    void take(const float* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            pending_.push_back(p[i]);
            float a = p[i] < 0 ? -p[i] : p[i];
            if (a > peak.load()) peak = a;
            if (pending_.size() == size_t(MIC_FRAME)) {
                uint8_t out[1000];
                int len = opus_encode_float(enc_, pending_.data(), MIC_FRAME, out, int(sizeof out));
                if (len > 0 && on_packet_) on_packet_(out, size_t(len), seq_++);
                packets++;
                pending_.clear();
            }
        }
    }

    OnPacket on_packet_;
    OpusEncoder* enc_ = nullptr;
    pw_thread_loop* loop_ = nullptr;
    pw_stream* stream_ = nullptr;
    std::vector<float> pending_;
    uint32_t seq_ = 0;
};

}  // namespace fp
