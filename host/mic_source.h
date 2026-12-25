// Host microphone: a virtual "Farpoint microphone (Farstation)" in the desktop user's PipeWire, fed by
// Farstation's microphone.
//
// During a session the host adds a PipeWire stream with media.class Audio/Source: to the desktop it is
// an input device. Its session priority is above the local devices, so it becomes the default input
// while the session runs (the user's configured default is not changed). The node runs only while an
// application records from it; on_active reports that, and the host asks the client to capture only
// then (privacy; no work otherwise).
//
// Farstation's samples arrive in 10 ms packets on another clock. They queue in a buffer held at about
// 30 ms by a small rate correction (at most +-0.2 %, windowed-sinc interpolation as in the client's
// playback); after a gap it primes again, and a backlog (e.g. after a stall) is cut back at once.
#pragma once

#include "../common/farpoint_proto.h"
#include "../common/farpoint_resample.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/result.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace fp {

class MicSource {
public:
    static constexpr int kTargetMs = 30, kMaxMs = 150;

    ~MicSource() { stop(); }

    // on_active(true) when an application starts recording from the virtual microphone, false when
    // the last one stops. Called on the PipeWire thread.
    bool start(const std::string& runtime_dir, std::function<void(bool)> on_active, std::string* err) {
        static std::once_flag once;
        std::call_once(once, [] { pw_init(nullptr, nullptr); });
        on_active_ = std::move(on_active);
        sinc_ = sinc_table();
        loop_ = pw_thread_loop_new("farpoint-mic", nullptr);
        if (!loop_) return fail(err, "PipeWire thread loop");
        std::string remote = runtime_dir + "/pipewire-0";
        char latency[32];
        std::snprintf(latency, sizeof latency, "%d/%d", MIC_FRAME, AUDIO_RATE);
        pw_properties* props = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CLASS, "Audio/Source", PW_KEY_NODE_NAME, node_name.c_str(),
            PW_KEY_NODE_DESCRIPTION, "Farpoint microphone (Farstation)", PW_KEY_NODE_LATENCY, latency,
            PW_KEY_PRIORITY_SESSION, "2000", PW_KEY_REMOTE_NAME, remote.c_str(), "audio.position", "FL,FR", nullptr);
        static const pw_stream_events events = [] {
            pw_stream_events e{};
            e.version = PW_VERSION_STREAM_EVENTS;
            e.process = &MicSource::on_process;
            e.state_changed = &MicSource::on_state;
            return e;
        }();
        pw_thread_loop_lock(loop_);
        stream_ = pw_stream_new_simple(pw_thread_loop_get_loop(loop_), "farpoint-mic", props, &events, this);
        if (!stream_) {
            pw_thread_loop_unlock(loop_);
            return fail(err, "PipeWire stream (is the desktop's PipeWire at " + remote + "?)");
        }
        uint8_t buf[1024];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
        spa_audio_info_raw info{};
        info.format = SPA_AUDIO_FORMAT_F32;
        info.rate = AUDIO_RATE;
        // Stereo, the voice in both channels: PipeWire doesn't spread a MONO channel over FL/FR, so apps
        // asking for stereo (most, through the PulseAudio API) got silence; asking for mono still works
        // (the two channels mixed down are the voice).
        info.channels = 2;
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
        const spa_pod* params[1] = {spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info)};
        int r = pw_stream_connect(stream_, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                                  pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                                  PW_STREAM_FLAG_RT_PROCESS), params, 1);
        pw_thread_loop_unlock(loop_);
        if (r < 0) return fail(err, std::string("connect microphone: ") + spa_strerror(r));
        if (pw_thread_loop_start(loop_) < 0) return fail(err, "start PipeWire thread loop");
        return true;
    }

    void stop() {
        if (loop_) pw_thread_loop_stop(loop_);
        if (stream_) { pw_stream_destroy(stream_); stream_ = nullptr; }
        if (loop_) { pw_thread_loop_destroy(loop_); loop_ = nullptr; }
    }

    // Decoded mono samples from Farstation (network thread).
    void push(const float* pcm, size_t n) {
        std::lock_guard<std::mutex> l(m_);
        buf_.insert(buf_.end(), pcm, pcm + n);
        received_ += n;
        double level = double(buf_.size()) - pos_;
        if (level > kMaxMs * AUDIO_RATE / 1000.0) {   // backlog: cut back to the target at once
            pos_ = double(buf_.size()) - kTargetMs * AUDIO_RATE / 1000.0;
            cut_++;
        }
    }

    // Per-second figures as "key=value ..." (resets the counters).
    std::string stats() {
        std::lock_guard<std::mutex> l(m_);
        char s[256];
        std::snprintf(s, sizeof s, "active=%d received_ms=%.0f level_ms=%.1f underrun_ms=%.1f cuts=%llu ratio_ppm=%.0f",
                      active_ ? 1 : 0, double(received_) * 1000 / AUDIO_RATE, (double(buf_.size()) - pos_) * 1000 / AUDIO_RATE,
                      double(underrun_) * 1000 / AUDIO_RATE, (unsigned long long)cut_, (ratio_ - 1) * 1e6);
        // (level_ms: the instantaneous level; the steering uses its average)
        received_ = underrun_ = cut_ = 0;
        return s;
    }

    std::string node_name = "farpoint-mic";

private:
    static bool fail(std::string* err, const std::string& what) {
        if (err) *err = what;
        return false;
    }

    static void on_state(void* data, pw_stream_state, pw_stream_state now, const char*) {
        auto* self = static_cast<MicSource*>(data);
        bool active = now == PW_STREAM_STATE_STREAMING;
        {
            std::lock_guard<std::mutex> l(self->m_);
            if (active == self->active_) return;
            self->active_ = active;
            self->buf_.clear();       // stale samples from before: start fresh
            self->pos_ = 0;
            self->priming_ = true;
        }
        if (self->on_active_) self->on_active_(active);
    }

    static void on_process(void* data) {
        auto* self = static_cast<MicSource*>(data);
        pw_buffer* b = pw_stream_dequeue_buffer(self->stream_);
        if (!b) return;
        spa_data& d = b->buffer->datas[0];
        if (d.data) {
            uint32_t max = d.maxsize / (2 * sizeof(float));
            uint32_t n = b->requested ? std::min<uint32_t>(uint32_t(b->requested), max) : std::min<uint32_t>(MIC_FRAME, max);
            auto* out = static_cast<float*>(d.data);
            self->fill(out, n);                                   // mono into the first n floats
            for (uint32_t i = n; i-- > 0;) out[2 * i] = out[2 * i + 1] = out[i];   // then both channels (back to front)
            d.chunk->offset = 0;
            d.chunk->stride = int32_t(2 * sizeof(float));
            d.chunk->size = n * 2 * sizeof(float);
        }
        pw_stream_queue_buffer(self->stream_, b);
    }

    void fill(float* out, uint32_t n) {
        std::lock_guard<std::mutex> l(m_);
        const double target = kTargetMs * AUDIO_RATE / 1000.0;
        double level = double(buf_.size()) - pos_;
        if (priming_ && level < target) {   // (re)starting: wait for a cushion
            std::fill(out, out + n, 0.0f);
            return;
        }
        if (priming_) level_ema_ = level;
        priming_ = false;
        // The level saw-tooths by a packet (10 ms) as packets arrive: steer on its average over about a
        // second, gently (10 ms off target -> 0.05 %), within +-0.2 %. Clock drift is tens of ppm.
        level_ema_ += 0.01 * (level - level_ema_);
        ratio_ = std::clamp(1.0 + 0.05 * ((level_ema_ - target) / AUDIO_RATE), 0.998, 1.002);
        if (level < double(n) * ratio_ + kSincTaps) {   // ran dry: silence, then prime again
            std::fill(out, out + n, 0.0f);
            underrun_ += n;
            priming_ = true;
            return;
        }
        double p = pos_;
        for (uint32_t i = 0; i < n; ++i) {
            int64_t fl = int64_t(std::floor(p));
            double frac = p - double(fl);
            double phf = frac * kSincPhases;
            int ph = int(phf);
            float mix = float(phf - ph);
            const float* h0 = &sinc_[size_t(ph) * kSincTaps];
            const float* h1 = h0 + kSincTaps;
            float v = 0;
            for (int k = 0; k < kSincTaps; ++k) {
                int64_t idx = fl - (kSincTaps / 2 - 1) + k;
                float x = idx >= 0 && idx < int64_t(buf_.size()) ? buf_[size_t(idx)] : 0.0f;
                v += (h0[k] + mix * (h1[k] - h0[k])) * x;
            }
            out[i] = v;
            p += ratio_;
        }
        pos_ = p;
        // Drop what's played (keep the taps' history).
        size_t drop = pos_ > kSincTaps ? size_t(pos_) - kSincTaps : 0;
        if (drop > 4096) {
            buf_.erase(buf_.begin(), buf_.begin() + long(drop));
            pos_ -= double(drop);
        }
    }

    std::function<void(bool)> on_active_;
    pw_thread_loop* loop_ = nullptr;
    pw_stream* stream_ = nullptr;
    std::vector<float> sinc_;
    std::mutex m_;
    std::vector<float> buf_;     // mono samples; pos_ is the read position into it
    double pos_ = 0, ratio_ = 1.0, level_ema_ = 0;
    bool active_ = false, priming_ = true;
    uint64_t received_ = 0, underrun_ = 0, cut_ = 0;
};

}  // namespace fp
