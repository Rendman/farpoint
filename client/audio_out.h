// Client audio: plays the session's Opus stream through the desktop user's PipeWire on Farstation,
// in step with the video.
//
// Sync rule. Each packet carries the host time h at which its first sample was played into the
// host's virtual sink (same clock as the video commit times). The client plays sample h so that it
// leaves the speaker at
//     h + video_delay + sink_latency + extra_offset          (all on the host clock)
// where video_delay is the client's measured commit->screen delay (smoothed). Locally the desktop
// would have played the sample at h + its device latency while showing the matching frame at
// commit + scanout; streaming delays the frame by video_delay, so delaying the sound by the same
// amount keeps the audio/video relation the desktop intended (sink_latency stands in for the device
// latency apps compensate for). PipeWire's time report (pw_time: delay to the device, plus samples
// buffered in its converter) says when the next sample written will reach the speaker, so the target
// is met to within a cycle, and a small resampling correction (at most +-0.2 %) keeps it there across
// the two machines' clock drift. Large errors (start, gaps) are corrected at once.
//
// A slow output (Bluetooth headphones: 150-250 ms of their own) can't meet that: a sample would have to
// be written before it arrived. The target is then at least the earliest a sample can be played: the
// output's delay, plus one playback cycle (a cycle reads samples up to a cycle ahead of its start), plus
// how late packets arrive after their host time (measured: the host's capture quantum, the 5 ms chunk,
// the network; a recent high percentile). Below that, the newest samples a cycle reads haven't arrived
// and play as silence: a click per cycle, more as arrivals drift later. The sound then lags the picture
// by the difference, as Bluetooth audio does on any machine. That floor rises at once and falls slowly
// (1 ms/s, within the rate correction), or in one step when the output gets much faster (switched back
// to a speaker).
//
// The rate correction is a windowed-sinc interpolator over the buffered samples (16 taps, 512 phases):
// its only state is the read position, so the rate can change every cycle without glitches. (speexdsp's
// resampler corrupts its state when its fractional rate is changed continuously: out-of-bounds reads,
// clicks, then a crash.)
#pragma once

#include "../common/farpoint_proto.h"
#include "../common/farpoint_resample.h"

#include <opus/opus.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/result.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <deque>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fp {

// PipeWire runtime directory of the desktop user on seat0: the active session's user, else the first
// user with a session on the seat (on Farstation, the MATE user while the session holds its own VT).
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

class AudioOut {
public:
    struct Config {
        std::string runtime_dir;
        double sink_latency_ms = 5.333;   // host sink's reported latency (AUDIO sink_latency_us)
        double extra_offset_ms = 0;       // user trim: + plays later, - earlier
        std::string target;               // output node name (empty: the desktop's default output)
        int test_stall_ms = 0, test_stall_every_ms = 0;   // tests: the playback callback stalls (a late graph)
    };

    ~AudioOut() { stop(); }

    // host_minus_client: host CLOCK_MONOTONIC minus client CLOCK_MONOTONIC (ns);
    // video_delay_ms: current commit->screen delay of the video.
    bool start(const Config& cfg, std::function<int64_t()> host_minus_client, std::function<double()> video_delay_ms,
               std::string* err) {
        static std::once_flag once;
        std::call_once(once, [] { pw_init(nullptr, nullptr); });
        cfg_ = cfg;
        host_minus_client_ = std::move(host_minus_client);
        video_delay_ms_ = std::move(video_delay_ms);
        int e = 0;
        dec_ = opus_decoder_create(AUDIO_RATE, AUDIO_CHANNELS, &e);
        if (!dec_) return fail(err, "Opus decoder");
        sinc_ = sinc_table();
        loop_ = pw_thread_loop_new("farpoint-audio", nullptr);
        if (!loop_) return fail(err, "PipeWire thread loop");
        std::string remote = cfg.runtime_dir + "/pipewire-0";
        pw_properties* props = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback", PW_KEY_APP_NAME, "Farpoint",
            PW_KEY_NODE_NAME, "farpoint-client", PW_KEY_NODE_DESCRIPTION, "Farpoint session",
            PW_KEY_NODE_LATENCY, "256/48000", PW_KEY_REMOTE_NAME, remote.c_str(), nullptr);
        if (!cfg.target.empty()) pw_properties_set(props, PW_KEY_TARGET_OBJECT, cfg.target.c_str());
        static const pw_stream_events events = [] {
            pw_stream_events ev{};
            ev.version = PW_VERSION_STREAM_EVENTS;
            ev.process = &AudioOut::on_process;
            return ev;
        }();
        pw_thread_loop_lock(loop_);
        stream_ = pw_stream_new_simple(pw_thread_loop_get_loop(loop_), "farpoint-playback", props, &events, this);
        if (!stream_) {
            pw_thread_loop_unlock(loop_);
            return fail(err, "PipeWire stream (desktop PipeWire at " + remote + "?)");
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
        // RT_PROCESS: fill() runs on PipeWire's real-time data thread, not this loop's ordinary thread, so a
        // busy CPU (video decode, decryption) can't make it late (a late callback is an audible gap). fill()
        // only holds m_ briefly and does no I/O.
        int r = pw_stream_connect(stream_, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                                  pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                                  PW_STREAM_FLAG_RT_PROCESS), params, 1);
        pw_thread_loop_unlock(loop_);
        if (r < 0) return fail(err, std::string("connect playback: ") + spa_strerror(r));
        if (pw_thread_loop_start(loop_) < 0) return fail(err, "start PipeWire thread loop");
        return true;
    }

    void stop() {
        if (loop_) pw_thread_loop_stop(loop_);
        if (stream_) { pw_stream_destroy(stream_); stream_ = nullptr; }
        if (loop_) { pw_thread_loop_destroy(loop_); loop_ = nullptr; }
        if (dec_) { opus_decoder_destroy(dec_); dec_ = nullptr; }
    }

    // UDP thread: decode one packet (concealing lost ones before it) into the jitter buffer.
    void packet(const AudioHeader& h, const uint8_t* payload, size_t len) {
        if (h.channels != AUDIO_CHANNELS || h.samples != AUDIO_FRAME) return;
        std::vector<Chunk> add;
        bool disc = (h.flags & AF_DISCONTINUITY) != 0;
        uint32_t missing = have_seq_ ? h.seq - next_seq_ : 0;
        if (have_seq_ && int32_t(missing) < 0) return;   // duplicate / reordered old packet
        if (have_seq_ && missing > 0 && missing <= 20 && !disc) {
            for (uint32_t i = 0; i < missing; ++i) {      // Opus packet-loss concealment keeps the timeline
                Chunk c;
                c.host_ts = h.host_ts_ns - uint64_t(missing - i) * kChunkNs;
                if (opus_decode_float(dec_, nullptr, 0, c.pcm, AUDIO_FRAME, 0) != AUDIO_FRAME)
                    std::fill(std::begin(c.pcm), std::end(c.pcm), 0.0f);
                add.push_back(c);
            }
            lost_ += missing;
        } else if (have_seq_ && missing > 20) {
            lost_ += missing;
        }
        Chunk c;
        c.host_ts = h.host_ts_ns;
        int got = opus_decode_float(dec_, payload, int(len), c.pcm, AUDIO_FRAME, 0);
        if (got != AUDIO_FRAME) { decode_errors_++; return; }
        add.push_back(c);
        have_seq_ = true;
        next_seq_ = h.seq + 1;
        received_++;
        std::lock_guard<std::mutex> l(m_);
        for (auto& a : add) {
            // Sample index: a chunk that follows the previous one in time (within 1 ms) continues it
            // exactly, so playback reads contiguous samples; the timestamps only measure sync.
            int64_t gap_ns = have_last_ ? int64_t(a.host_ts) - int64_t(last_ts_ + kChunkNs) : 0;
            if (!have_last_ || disc || gap_ns < -int64_t(kChunkNs)) {
                if (have_last_ && gap_ns < -int64_t(kChunkNs)) jitter_.clear();   // host timeline restarted
                a.index = have_last_ ? last_index_ + AUDIO_FRAME + 4 * AUDIO_FRAME : 0;   // new segment
                locked_ = false;
            } else if (std::llabs(gap_ns) <= 1000000) {
                a.index = last_index_ + AUDIO_FRAME;
            } else {
                a.index = last_index_ + AUDIO_FRAME + std::max<int64_t>(0, std::llround(double(gap_ns) * AUDIO_RATE / 1e9));
            }
            have_last_ = true;
            last_ts_ = a.host_ts;
            last_index_ = a.index;
            jitter_.push_back(a);
        }
        while (jitter_.size() > 80) { jitter_.pop_front(); overflow_++; }   // > 400 ms queued: stale
        // How late after its host time this packet arrived (host clock): the floor's arrival term.
        // Not in a new timeline's first 200 ms: when sound starts after a silence the first packets carry
        // the backlog of the host's capture starting again (late by up to the term's cap, and dropped or
        // played late anyway); counting them put 60 ms on the delay, coming off at 1 ms per second, every
        // time sound started after a pause.
        double late = double(int64_t(mono_ns()) + host_minus_client_()) - double(h.host_ts_ns);
        arrival_lead_ms_.push_back((target_ns_.load() - late) / 1e6);   // for stats
        if (disc) settle_ = 40;
        if (settle_ > 0) settle_--;
        else note_arrival(late);
    }

    // Per-second stats as "key=value ..." (resets the window).
    std::string stats() {
        std::lock_guard<std::mutex> l(m_);
        auto pct = [](std::vector<double> v, double p) {
            if (v.empty()) return 0.0;
            std::sort(v.begin(), v.end());
            return v[size_t(p * double(v.size() - 1) + 0.5)];
        };
        std::vector<double> abs_err;
        for (double e : err_ms_) abs_err.push_back(std::fabs(e));
        char s[700];
        std::snprintf(s, sizeof s,
                      "received=%llu lost=%llu decode_errors=%llu overflow=%llu late_dropped=%llu underrun_ms=%.1f "
                      "idle_ms=%.1f jumps=%llu resyncs=%llu sync_err_ms_p50=%.3f sync_err_abs_ms_p95=%.3f sync_err_abs_ms_max=%.3f "
                      "ratio_ppm=%.0f device_delay_ms=%.2f target_delay_ms=%.2f arrival_lead_ms_p5=%.2f arrival_late_ms=%.2f cycles=%llu",
                      (unsigned long long)received_.exchange(0), (unsigned long long)lost_.exchange(0),
                      (unsigned long long)decode_errors_.exchange(0), (unsigned long long)overflow_,
                      (unsigned long long)late_dropped_, double(underrun_frames_) * 1000.0 / AUDIO_RATE,
                      double(idle_frames_) * 1000.0 / AUDIO_RATE, (unsigned long long)jumps_, (unsigned long long)resyncs_, pct(err_ms_, 0.5), pct(abs_err, 0.95), pct(abs_err, 1.0),
                      (ratio_ - 1.0) * 1e6, device_delay_ms_, target_ns_.load() / 1e6, pct(arrival_lead_ms_, 0.05),
                      late_ns_.load() / 1e6, (unsigned long long)cycles_);
        overflow_ = late_dropped_ = resyncs_ = jumps_ = cycles_ = underrun_frames_ = idle_frames_ = 0;
        err_ms_.clear();
        arrival_lead_ms_.clear();
        return s;
    }

private:
    static constexpr uint64_t kChunkNs = uint64_t(AUDIO_FRAME) * 1000000000ull / AUDIO_RATE;   // 5 ms
    struct Chunk {
        uint64_t host_ts = 0;                       // host sink time of pcm[0]
        int64_t index = 0;                          // sample index of pcm[0] (contiguous within a segment)
        float pcm[AUDIO_FRAME * AUDIO_CHANNELS];
    };

    static bool fail(std::string* err, const std::string& what) {
        if (err) *err = what;
        return false;
    }

    // Per 200 packets (1 s), the second latest arrival (p99.5) becomes the arrival term: rising by at most
    // 10 ms per second, else falling 1 ms per second (one cycle's slack lost to a passing burst costs a
    // click). (Rising at once, one stall - the host's capture starting up unevenly - put the term at its
    // 60 ms cap, and the delay took most of a minute to come back down.)
    void note_arrival(double late_ns) {
        late_win_.push_back(std::clamp(late_ns, 0.0, kMaxLateNs));
        if (late_win_.size() < 200) return;
        std::nth_element(late_win_.begin(), late_win_.end() - 2, late_win_.end());
        double cand = *(late_win_.end() - 2), cur = late_ns_.load();
        late_ns_ = cand >= cur ? std::min(cand, cur + kLateRiseNs) : std::max(cand, cur - 1e6);
        late_win_.clear();
    }

    static void on_process(void* data) { static_cast<AudioOut*>(data)->process(); }

    // Windowed-sinc interpolation (common/farpoint_resample.h).
    static constexpr int kTaps = kSincTaps, kPhases = kSincPhases;

    // Host time of (fractional) sample position pos, from the nearest chunk at or before it.
    double time_of(double pos) const {
        const Chunk* best = nullptr;
        for (const Chunk& c : jitter_)
            if (double(c.index) <= pos && (!best || c.index > best->index)) best = &c;
        if (!best) best = &jitter_.front();
        return double(int64_t(best->host_ts)) + (pos - double(best->index)) * 1e9 / AUDIO_RATE;
    }

    // Sample position to play at host time t: inside a buffered chunk, else -1.
    double index_at(double t) const {
        for (const Chunk& c : jitter_) {
            double off = (t - double(int64_t(c.host_ts))) * AUDIO_RATE / 1e9;
            if (off >= 0 && off < AUDIO_FRAME) return double(c.index) + off;
        }
        return -1;
    }

    // Copies samples [from, from + frames) into win_ (zeros where none); returns how many were missing.
    size_t window(int64_t from, size_t frames) {
        win_.assign(frames * AUDIO_CHANNELS, 0.0f);
        size_t have = 0;
        for (const Chunk& c : jitter_) {
            int64_t lo = std::max(from, c.index), hi = std::min(from + int64_t(frames), c.index + AUDIO_FRAME);
            if (lo >= hi) continue;
            std::copy(c.pcm + (lo - c.index) * AUDIO_CHANNELS, c.pcm + (hi - c.index) * AUDIO_CHANNELS,
                      win_.begin() + (lo - from) * AUDIO_CHANNELS);
            have += size_t(hi - lo);
        }
        return frames - have;
    }

    void process() {
        pw_buffer* b = pw_stream_dequeue_buffer(stream_);
        if (!b) return;
        spa_data& d = b->buffer->datas[0];
        if (!d.data) { pw_stream_queue_buffer(stream_, b); return; }
        uint32_t max_frames = d.maxsize / (sizeof(float) * AUDIO_CHANNELS);
        uint32_t n = b->requested ? std::min<uint32_t>(uint32_t(b->requested), max_frames) : std::min<uint32_t>(256, max_frames);
        auto* out = static_cast<float*>(d.data);
        fill(out, n);
        d.chunk->offset = 0;
        d.chunk->stride = int32_t(sizeof(float) * AUDIO_CHANNELS);
        d.chunk->size = n * sizeof(float) * AUDIO_CHANNELS;
        pw_stream_queue_buffer(stream_, b);
    }

    void fill(float* out, uint32_t n) {
        if (cfg_.test_stall_ms > 0) {   // tests only: imitate a late callback (the output's graph hiccuped)
            uint64_t now_ns = mono_ns();
            if (!test_last_stall_) test_last_stall_ = now_ns;
            if (now_ns - test_last_stall_ >= uint64_t(cfg_.test_stall_every_ms) * 1000000ull) {
                test_last_stall_ = now_ns;
                std::this_thread::sleep_for(std::chrono::milliseconds(cfg_.test_stall_ms));
            }
        }
        // When will the first sample written now leave the speaker (client clock)?
        pw_time t{};
        pw_stream_get_time_n(stream_, &t, sizeof t);
        int64_t now = t.now ? t.now : int64_t(mono_ns());
        double dev_ns = t.rate.denom ? double(t.delay) * 1e9 * t.rate.num / t.rate.denom : 0.0;
        dev_ns += double(t.buffered) * 1e9 / AUDIO_RATE;
        double target = (video_delay_ms_() + cfg_.sink_latency_ms + cfg_.extra_offset_ms) * 1e6;
        // The earliest a sample can be heard after it's captured (see the header).
        double floor_ns = dev_ns + (double(n) + kTaps) * 1e9 / AUDIO_RATE + late_ns_.load() + kSafetyNs;
        if (floor_ns > slow_floor_ns_ || floor_ns < slow_floor_ns_ - 50e6) slow_floor_ns_ = floor_ns;
        else slow_floor_ns_ = std::max(floor_ns, slow_floor_ns_ - 1e9 * n / AUDIO_RATE / 1000.0);
        target = std::max(target, slow_floor_ns_);
        target_ns_ = target;
        // The host-time sample that should be heard then.
        double want = double(now) + dev_ns + double(host_minus_client_()) - target;

        std::lock_guard<std::mutex> l(m_);
        cycles_++;
        device_delay_ms_ = dev_ns / 1e6;
        // Silence: "idle" when nothing is due (the workstation plays nothing), "underrun" when audio is
        // playing and the samples we need aren't there.
        auto silence = [&](bool underrun) {
            std::fill(out, out + size_t(n) * AUDIO_CHANNELS, 0.0f);
            (underrun ? underrun_frames_ : idle_frames_) += n;
        };
        if (jitter_.empty()) { silence(locked_); locked_ = false; return; }
        // The workstation stopped sending (a paused video, nothing playing): everything queued is played and
        // even a late packet would be due by now. Idle, not underrun (the last chunk stays queued for
        // time_of, so the queue never empties by itself and the silence counted as underrun throughout).
        if (locked_ && pos_ - kTaps >= double(jitter_.back().index + AUDIO_FRAME) &&
            double(int64_t(jitter_.back().host_ts + kChunkNs)) + kMaxLateNs < want) {
            jitter_.clear();
            silence(false);
            locked_ = false;
            return;
        }
        double err = locked_ ? time_of(pos_) - want : 0.0;   // > 0: we'd play too early
        // A step, not drift: the output's timeline jumped (a late callback / graph hiccup on this machine,
        // a clock correction). The rate correction (+-0.2 %, 2 ms per second) would take seconds to catch
        // up, out of sync all the while: jump to the right sample instead, with a 2 ms fade-in.
        if (locked_ && (std::fabs(err - last_err_) > 3e6 || std::fabs(err) > 8e6)) {
            locked_ = false;
            (std::fabs(err) > 20e6 ? resyncs_ : jumps_)++;
        }
        last_err_ = err;
        if (!locked_) {
            // Start, or after a gap/jump: go straight to the sample due now, or wait for it.
            double at = index_at(want);
            if (at < 0) {
                if (want < double(int64_t(jitter_.front().host_ts))) { silence(false); return; }   // not due yet
                while (!jitter_.empty() && double(int64_t(jitter_.front().host_ts + kChunkNs)) < want) {
                    jitter_.pop_front();                                                       // all past
                    late_dropped_++;
                }
                silence(true);
                return;
            }
            pos_ = at;
            locked_ = true;
            err = time_of(pos_) - want;
            last_err_ = err;
            fade_in_ = 0;   // ramp up from silence: no click on a jump
        }
        err_ms_.push_back(err / 1e6);
        // Proportional correction: 1 ms of error -> 0.05 % rate change, within +-0.2 %.
        ratio_ = std::clamp(1.0 - 0.5 * (err / 1e9), 0.998, 1.002);

        // Source window covering every tap of this cycle's output samples.
        int64_t first = int64_t(std::floor(pos_)) - (kTaps / 2 - 1);
        size_t span = size_t(std::ceil(double(n) * ratio_)) + kTaps + 2;
        size_t missing = window(first, span);
        if (missing) underrun_frames_ += std::min<size_t>(missing, n);
        double p = pos_;
        for (uint32_t i = 0; i < n; ++i) {
            double fl = std::floor(p);
            double frac = p - fl;
            size_t base = size_t(int64_t(fl) - (kTaps / 2 - 1) - first);
            double phf = frac * kPhases;
            int ph = int(phf);
            float mix = float(phf - ph);
            const float* h0 = &sinc_[size_t(ph) * kTaps];
            const float* h1 = h0 + kTaps;
            float l = 0, r = 0;
            for (int k = 0; k < kTaps; ++k) {
                float h = h0[k] + mix * (h1[k] - h0[k]);
                l += h * win_[(base + size_t(k)) * 2];
                r += h * win_[(base + size_t(k)) * 2 + 1];
            }
            if (fade_in_ < kFade) {
                float g = float(fade_in_++) / kFade;
                l *= g;
                r *= g;
            }
            out[i * 2] = l;
            out[i * 2 + 1] = r;
            p += ratio_;
        }
        pos_ = p;
        // Drop chunks already played (keep the current one for time_of).
        while (jitter_.size() > 1 && double(jitter_.front().index + AUDIO_FRAME) <= pos_ - kTaps) jitter_.pop_front();
    }

    Config cfg_;
    std::function<int64_t()> host_minus_client_;
    std::function<double()> video_delay_ms_;
    OpusDecoder* dec_ = nullptr;
    std::vector<float> sinc_, win_;
    static constexpr int kFade = 96;   // 2 ms fade-in after a resync
    static constexpr double kSafetyNs = 1.5e6;     // on top of the measured arrival term
    static constexpr double kMaxLateNs = 60e6;     // arrival term cap (a stall, not the network)
    static constexpr double kLateRiseNs = 10e6;    // arrival term: most it rises per second
    std::atomic<double> late_ns_{10e6};            // arrival term: packets arrive this late after host time
    std::vector<double> late_win_;                 // UDP thread: this second's arrival lateness
    int settle_ = 40;                              // UDP thread: packets left in a new timeline's start (not measured)
    double slow_floor_ns_ = 0;
    pw_thread_loop* loop_ = nullptr;
    pw_stream* stream_ = nullptr;

    // UDP thread
    bool have_seq_ = false;
    uint32_t next_seq_ = 0;
    std::atomic<uint64_t> received_{0}, lost_{0}, decode_errors_{0};

    // shared (m_)
    std::mutex m_;
    std::deque<Chunk> jitter_;
    double pos_ = 0;             // source position (sample index, fractional) of the next output sample
    int fade_in_ = kFade;
    bool locked_ = false;
    bool have_last_ = false;     // UDP side of the index assignment (under m_)
    uint64_t last_ts_ = 0;
    int64_t last_index_ = 0;
    double ratio_ = 1.0;
    double device_delay_ms_ = 0;
    std::atomic<double> target_ns_{0};
    std::vector<double> err_ms_, arrival_lead_ms_;
    uint64_t overflow_ = 0, late_dropped_ = 0, resyncs_ = 0, jumps_ = 0, cycles_ = 0, underrun_frames_ = 0, idle_frames_ = 0;
    double last_err_ = 0;        // the previous cycle's sync error (a sudden change is a step)
    uint64_t test_last_stall_ = 0;
};

}  // namespace fp
