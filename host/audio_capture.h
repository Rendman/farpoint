// Host audio: a virtual "Farpoint" speaker in the desktop user's PipeWire, captured in 5 ms chunks.
//
// During a session the host adds a PipeWire stream with media.class Audio/Sink: to the desktop it is
// an output device ("Farpoint (Farstation)"). Its session priority is above the local devices, so it
// becomes the default output while the user's speaker is away on the KVM; the user's configured
// default is not changed and comes back when the sink disappears at session end.
//
// Timestamps: each chunk carries the CLOCK_MONOTONIC time at which its first sample was played into
// the sink (the graph cycle time, advanced sample by sample and steered slowly towards the cycle
// times, so it follows the system clock without jumps). Video commit times use the same clock, which
// is what lets the client keep audio in step with the picture.
#pragma once

#include "../common/farpoint_proto.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/result.h>

#include <atomic>
#include <cmath>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace fp {

// PipeWire runtime directory of the desktop user on seat0: the active session's user, else the first
// user with a session on the seat.
inline std::string seat_user_runtime_dir() {
    std::ifstream f("/run/systemd/seats/seat0");
    std::string line, active, uids;
    while (std::getline(f, line)) {
        if (line.rfind("ACTIVE_UID=", 0) == 0) active = line.substr(11);
        else if (line.rfind("UIDS=", 0) == 0) uids = line.substr(5);
    }
    std::string uid = active;
    if (uid.empty()) { std::istringstream is(uids); is >> uid; }
    return uid.empty() ? std::string() : "/run/user/" + uid;
}

class AudioCapture {
public:
    // One AUDIO_FRAME-frame chunk of interleaved float stereo, its sink time, and whether the
    // timeline restarted before it (the sink was idle or the graph jumped).
    using OnChunk = std::function<void(const float* pcm, uint64_t ts_ns, bool discontinuity)>;
    static constexpr uint32_t kQuantum = 256;   // requested graph quantum at 48 kHz: 5.3 ms

    ~AudioCapture() { stop(); }

    std::string node_name = "farpoint";   // tests use their own, beside a running host's
    bool start(const std::string& runtime_dir, OnChunk on_chunk, std::string* err) {
        static std::once_flag once;
        std::call_once(once, [] { pw_init(nullptr, nullptr); });
        on_chunk_ = std::move(on_chunk);
        loop_ = pw_thread_loop_new("farpoint-audio", nullptr);
        if (!loop_) return fail(err, "PipeWire thread loop");
        std::string remote = runtime_dir + "/pipewire-0";
        char latency[32];
        std::snprintf(latency, sizeof latency, "%u/%d", kQuantum, AUDIO_RATE);
        pw_properties* props = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CLASS, "Audio/Sink", PW_KEY_NODE_NAME, node_name.c_str(),
            PW_KEY_NODE_DESCRIPTION, "Farpoint (Farstation)", PW_KEY_NODE_LATENCY, latency,
            PW_KEY_PRIORITY_SESSION, "2000", PW_KEY_REMOTE_NAME, remote.c_str(), "audio.position", "FL,FR",
            nullptr);
        static const pw_stream_events events = [] {
            pw_stream_events e{};
            e.version = PW_VERSION_STREAM_EVENTS;
            e.process = &AudioCapture::on_process;
            e.state_changed = &AudioCapture::on_state;
            return e;
        }();
        pw_thread_loop_lock(loop_);
        stream_ = pw_stream_new_simple(pw_thread_loop_get_loop(loop_), "farpoint-sink", props, &events, this);
        if (!stream_) {
            pw_thread_loop_unlock(loop_);
            return fail(err, "PipeWire stream (is the desktop's PipeWire at " + remote + "?)");
        }
        uint8_t buf[1024];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
        spa_audio_info_raw info{};
        info.format = SPA_AUDIO_FORMAT_F32;
        info.rate = AUDIO_RATE;
        info.channels = AUDIO_CHANNELS;
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
        const spa_pod* params[1] = {spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info)};
        int r = pw_stream_connect(stream_, PW_DIRECTION_INPUT, PW_ID_ANY,
                                  pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS), params, 1);
        pw_thread_loop_unlock(loop_);
        if (r < 0) return fail(err, std::string("connect sink: ") + spa_strerror(r));
        if (pw_thread_loop_start(loop_) < 0) return fail(err, "start PipeWire thread loop");
        return true;
    }

    void stop() {
        if (loop_) pw_thread_loop_stop(loop_);
        if (stream_) { pw_stream_destroy(stream_); stream_ = nullptr; }
        if (loop_) { pw_thread_loop_destroy(loop_); loop_ = nullptr; }
    }

    // Per-second counters (read and reset by the caller).
    std::atomic<uint64_t> chunks{0}, discontinuities{0}, cycles{0};
    std::atomic<uint32_t> last_quantum{0};
    std::atomic<int> state{0};          // pw_stream_state
    std::atomic<double> anchor_err_ms{0};   // last cycle-time error of the running timeline

private:
    static bool fail(std::string* err, const std::string& what) {
        if (err) *err = what;
        return false;
    }

    static void on_state(void* data, pw_stream_state, pw_stream_state now, const char*) {
        static_cast<AudioCapture*>(data)->state = int(now);
    }

    static void on_process(void* data) {
        auto* self = static_cast<AudioCapture*>(data);
        pw_buffer* b = pw_stream_dequeue_buffer(self->stream_);
        if (!b) return;
        spa_data& d = b->buffer->datas[0];
        if (d.data && d.chunk) {
            uint32_t offset = std::min(d.chunk->offset, d.maxsize);
            uint32_t size = std::min(d.chunk->size, d.maxsize - offset);
            pw_time t{};
            pw_stream_get_time_n(self->stream_, &t, sizeof t);
            self->take(static_cast<const float*>(static_cast<const void*>(static_cast<uint8_t*>(d.data) + offset)),
                       size / (sizeof(float) * AUDIO_CHANNELS), t.now ? uint64_t(t.now) : mono_ns());
        }
        pw_stream_queue_buffer(self->stream_, b);
    }

    void take(const float* p, uint32_t frames, uint64_t cycle_ns) {
        cycles++;
        last_quantum = frames;
        if (!frames) return;
        // Where this cycle's first sample sits on the running timeline.
        double expect = double(pend_ts_) + double(pend_frames_) * 1e9 / AUDIO_RATE;
        double e = double(int64_t(cycle_ns)) - expect;
        if (!running_ || std::fabs(e) > 20e6) {   // first cycle, or idle/jump: restart the timeline
            pend_.clear();
            pend_frames_ = 0;
            pend_ts_ = cycle_ns;
            disc_ = true;
            running_ = true;
            if (chunks || discontinuities) discontinuities++;
        } else {
            // Steer slowly (time constant ~ 1 s at 5 ms cycles) so the timeline follows the system
            // clock across sound-card/system clock drift without audible or visible jumps.
            pend_ts_ = uint64_t(int64_t(pend_ts_) + int64_t(e * 0.005));
            anchor_err_ms = e / 1e6;
        }
        pend_.insert(pend_.end(), p, p + size_t(frames) * AUDIO_CHANNELS);
        pend_frames_ += frames;
        size_t used = 0;
        while (pend_frames_ >= uint32_t(AUDIO_FRAME)) {
            on_chunk_(pend_.data() + used, pend_ts_, disc_);
            disc_ = false;
            chunks++;
            used += size_t(AUDIO_FRAME) * AUDIO_CHANNELS;
            pend_frames_ -= AUDIO_FRAME;
            pend_ts_ += uint64_t(AUDIO_FRAME) * 1000000000ull / AUDIO_RATE;
        }
        if (used) pend_.erase(pend_.begin(), pend_.begin() + long(used));
    }

    pw_thread_loop* loop_ = nullptr;
    pw_stream* stream_ = nullptr;
    OnChunk on_chunk_;
    std::vector<float> pend_;          // samples not yet emitted as a chunk
    uint32_t pend_frames_ = 0;
    uint64_t pend_ts_ = 0;             // sink time of pend_'s first sample
    bool running_ = false, disc_ = true;
};

}  // namespace fp
