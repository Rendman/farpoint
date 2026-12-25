// farpoint-host: Farpoint host service, M2 slice.
//
// Serves one Farstation client at a time (protocol: common/farpoint_proto.h):
//   * takes frames from farpoint-drm (/dev/farpoint-ctl) following the handoff
//     contract in driver/linux/farpoint_drm_uapi.h: copy out, release;
//   * encodes each accepted output as its own H.264 stream and sends it over UDP;
//   * injects the client's keyboard and mouse through uinput (one keyboard, one
//     relative mouse), releasing everything held when the session ends.
//
// Two frame paths, labelled in every log line:
//   * vaapi (M3, default when available): the frame's dma-buf is imported into
//     VAAPI, converted RGB->NV12 by the GPU's video processor and encoded with
//     h264_vaapi. No CPU readback.
//   * x264 (M2, the test guest has no hardware encoder): CPU readback of the
//     dma-buf, CPU colour conversion (swscale), CPU encode.
//
//   farpoint-host [--port N] [--bitrate MBPS] [--encoder auto|vaapi|x264] [--render PATH]
//                 [--hotplug-session] [--linger S] [--no-identity] [--1080p] [--x264-preset P] [--threads N]
// --hotplug-session: connect a client's outputs when its session starts and disconnect them when it
// ends, so a workstation desktop only gains the virtual monitors during a session. A session lost
// rather than ended (dropped connection, 3 s of silence) keeps them --linger S seconds (default 60):
// the same client reconnecting with the same monitors resumes on them, nothing hotplugged.
// Between sessions the virtual monitors stay connected, idle, in the last session's layout (saved in
// <state>/monitors; --restore-monitors connects them at boot), while no real monitor is connected: the
// desktop never goes without a monitor. --no-keep-monitors: only during a session.
// By default each virtual monitor presents the client monitor's identity (EDID make/model/serial) and
// its mode, so the desktop applies that monitor's saved arrangement and window placement; --no-identity
// keeps the farpoint identity, --1080p streams 1920x1080 at the client's refresh (the M2 behaviour).
// --bitrate is for 1920x1080 (default 40: 71 at 2560x1440); other sizes are scaled by pixel count.
// (20 was too few for games: a fixed ~75 KB per 1440p frame went blocky in busy scenes, Civ 6, 2026-11-28.)
// --trace PATH writes one CSV line per encoded frame (GPU path) with each stage's time relative to the
// compositor's commit; "%s" in PATH becomes the session id.
//
// Logs one JSON line per stream per second plus session events. --log-dir DIR (the service: /var/log/farpoint)
// keeps every line in compressed daily files there and only the events on stdout (common/farpoint_log.h);
// --log-days N: how long the files are kept (default 30).
#include "../common/farpoint_log.h"
#include "../common/farpoint_proto.h"
#include "../common/farpoint_tls.h"
#include "../driver/linux/farpoint_drm_uapi.h"
#include "audio_capture.h"
#include "mic_source.h"
#include "usb_attach.h"
#include "cam_sink.h"
#include "gpu_encode.h"

#include <opus/opus.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <dirent.h>
#include <dlfcn.h>
#include <limits.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/uinput.h>
#include <linux/netlink.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <csignal>
#include <cstdarg>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> g_stop{false};

void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void logf(const char* fmt, ...) {
    char small[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(small, sizeof small, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (size_t(n) < sizeof small) { fp::host_log().line(std::string(small, size_t(n))); return; }
    std::string big(size_t(n) + 1, '\0');
    va_start(ap, fmt);
    std::vsnprintf(big.data(), big.size(), fmt, ap);
    va_end(ap);
    big.resize(size_t(n));
    fp::host_log().line(big);
}

double ms_between(uint64_t a, uint64_t b) { return (double(b) - double(a)) / 1e6; }

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(p * double(v.size() - 1) + 0.5))];
}

bool send_all(fp::TlsConn& c, const std::string& s) { return c.write_all(s); }

// ---------------------------------------------------------------- input (uinput)

class Input {
public:
    bool open() {
        kbd_ = make("Farpoint keyboard", false);
        mouse_ = make("Farpoint mouse", true);
        return kbd_ >= 0 && mouse_ >= 0;
    }
    ~Input() {
        release_all("shutdown");
        for (int fd : {kbd_, mouse_})
            if (fd >= 0) { ioctl(fd, UI_DEV_DESTROY); close(fd); }
    }
    void key(int code, int value) {
        if (code <= 0 || code >= KEY_MAX || value < 0 || value > 2) return;
        bool is_button = code >= BTN_MISC && code < KEY_OK;
        int fd = is_button ? mouse_ : kbd_;
        if (value == 1) held_.insert(code);
        else if (value == 0) held_.erase(code);
        emit(fd, EV_KEY, code, value);
        emit(fd, EV_SYN, SYN_REPORT, 0);
    }
    void rel(int dx, int dy) {
        if (dx) emit(mouse_, EV_REL, REL_X, dx);
        if (dy) emit(mouse_, EV_REL, REL_Y, dy);
        emit(mouse_, EV_SYN, SYN_REPORT, 0);
    }
    void wheel(int v, int h) {
        if (v) emit(mouse_, EV_REL, REL_WHEEL, v);
        if (h) emit(mouse_, EV_REL, REL_HWHEEL, h);
        emit(mouse_, EV_SYN, SYN_REPORT, 0);
    }
    int keyboard_fd() const { return kbd_; }
    // LED changes the desktop made on our keyboard: (code, value) pairs.
    std::vector<std::pair<int, int>> read_leds() {
        std::vector<std::pair<int, int>> out;
        input_event ev;
        while (kbd_ >= 0 && read(kbd_, &ev, sizeof ev) == ssize_t(sizeof ev))
            if (ev.type == EV_LED) out.emplace_back(ev.code, ev.value);
        return out;
    }
    void release_all(const char* reason) {
        if (held_.empty()) return;
        logf("{\"event\":\"input_release_all\",\"reason\":\"%s\",\"held\":%zu}", reason, held_.size());
        auto held = held_;
        for (int code : held) key(code, 0);
        held_.clear();
    }

private:
    static int make(const char* name, bool mouse) {
        int fd = ::open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC);   // read: LED state from the desktop
        if (fd < 0) { perror("/dev/uinput"); return -1; }
        ioctl(fd, UI_SET_EVBIT, EV_KEY);
        if (mouse) {
            ioctl(fd, UI_SET_EVBIT, EV_REL);
            for (int r : {REL_X, REL_Y, REL_WHEEL, REL_HWHEEL}) ioctl(fd, UI_SET_RELBIT, r);
            for (int b = BTN_LEFT; b <= BTN_TASK; ++b) ioctl(fd, UI_SET_KEYBIT, b);
        } else {
            // Lock-key LEDs: the desktop sets them on this keyboard; the client lights Farstation's.
            ioctl(fd, UI_SET_EVBIT, EV_LED);
            for (int l : {LED_NUML, LED_CAPSL, LED_SCROLLL}) ioctl(fd, UI_SET_LEDBIT, l);
            for (int k = KEY_ESC; k < BTN_MISC; ++k) ioctl(fd, UI_SET_KEYBIT, k);
            for (int k = KEY_OK; k < KEY_MAX; ++k) ioctl(fd, UI_SET_KEYBIT, k);
        }
        uinput_setup us{};
        us.id.bustype = BUS_VIRTUAL;
        us.id.vendor = 0xFA00;
        us.id.product = mouse ? 2 : 1;
        std::snprintf(us.name, sizeof us.name, "%s", name);
        if (ioctl(fd, UI_DEV_SETUP, &us) || ioctl(fd, UI_DEV_CREATE)) { perror("uinput setup"); close(fd); return -1; }
        return fd;
    }
    static void emit(int fd, int type, int code, int value) {
        input_event ev{};
        ev.type = uint16_t(type);
        ev.code = uint16_t(code);
        ev.value = value;
        if (write(fd, &ev, sizeof ev) < 0) { /* device busy: drop, never block the session */ }
    }
    int kbd_ = -1, mouse_ = -1;
    std::set<int> held_;
};

// ---------------------------------------------------------------- streams

struct StagedFrame {               // newest copied-out frame of one output
    std::vector<uint8_t> pixels;   // tightly packed, width*4 per row
    uint32_t width = 0, height = 0, fourcc = 0, seq = 0, mode_gen = 0;
    uint64_t ts_ns = 0, copied_ns = 0;
    double readback_ms = 0;
    bool fresh = false;
    // GPU path, for --trace: when the frame was taken from the driver and converted
    uint64_t got_ns = 0, conv0_ns = 0, conv1_ns = 0;
    double import_ms = 0, sync_ms = 0;
    bool source_cached = false;
};

struct Stream {
    int id = 0;
    unsigned output = 0;
    int monitor = 0;
    std::mutex m;
    std::condition_variable cv;
    StagedFrame staged;            // written by the frame thread, read by the encoder
    std::atomic<bool> want_key{true};
    std::string key_reason = "start";
    // per-second counters (encoder thread only, except frames_in/replaced)
    std::atomic<uint64_t> frames_in{0}, replaced{0};
    std::thread th;
    // GPU path: the frame thread converts into an NV12 surface, the encoder thread encodes it
    std::shared_mutex gpu_m;       // unique: (re)open; shared: convert / encode
    std::unique_ptr<fp::GpuEncoder> gpu;
    std::atomic<uint32_t> gpu_gen{0};
    AVFrame* gpu_staged = nullptr; // under m
    uint32_t gpu_staged_gen = 0;
    // GPU path: the newest driver frame waiting for this stream's convert thread (under m; newest wins)
    bool raw_pending = false;
    farpoint_frame raw{};
    uint64_t raw_got_ns = 0;
    std::condition_variable raw_cv;
    std::thread conv_th;
    std::atomic<uint64_t> src_hits{0}, src_misses{0};   // per second: source imports reused / made
    uint32_t frame_no = 0;         // per-stream access unit number (encoder thread)
    bool has_ident = false;        // the output presents the client monitor's identity: EDID bytes 8-17
    uint8_t ident[10] = {};
    uint32_t w = 0, h = 0, mhz = 0; // the output's mode (kept for a resumed session)
    fp::MediaCipher cipher;        // this session's media key (encoder thread only), if encrypting
    std::atomic<uint64_t> crypt_ns{0};   // per second: time spent encrypting
};

struct Session {
    fp::TlsConn* ctrl = nullptr;   // the control connection (TLS)
    fp::MediaKey media;            // video/audio encryption key (from the TLS session), if the client asked
    int ctl = -1;                  // /dev/farpoint-ctl
    int udp = -1;
    sockaddr_in dest{};
    std::vector<std::unique_ptr<Stream>> streams;
    int bitrate_mbps = 40;
    std::string preset = "ultrafast";
    int threads = 4;
    bool gpu = false;              // vaapi frame path
    std::string render = "/dev/dri/renderD128";
    std::atomic<bool> active{true};
    std::mutex send_m;             // serialises control-channel writes
    FILE* trace = nullptr;         // --trace: one CSV line per encoded frame
    std::mutex trace_m;
};

// Session audio: the virtual sink's chunks, Opus-encoded, one datagram each to the client's UDP port.
// Outlives its session while a lost session lingers (paused: the sink stays, nothing is sent), so the
// desktop's audio streams stay on it and a resumed session continues where it was.
struct AudioSender {
    fp::AudioCapture capture;
    OpusEncoder* enc = nullptr;
    int udp = -1;                  // its own socket: the session's goes away with the session
    std::mutex dest_m;
    sockaddr_in dest{};            // under dest_m
    bool paused = true;            // under dest_m: until send_to()
    bool reset = false;            // under dest_m: fresh encoder state + discontinuity on the next chunk
    fp::MediaKey key;              // under dest_m: the current session's media key (applied on reset)
    fp::MediaCipher cipher;        // PipeWire thread only
    uint32_t seq = 0;
    uint64_t tick = 0, bytes = 0, packets = 0, send_errors = 0, max_lag_ns = 0;
    AudioSender() { udp = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0); }
    ~AudioSender() {
        capture.stop();
        if (enc) opus_encoder_destroy(enc);
        if (udp >= 0) close(udp);
    }
    void send_to(const sockaddr_in& d, const fp::MediaKey& k) {   // (re)start sending to a client
        std::lock_guard<std::mutex> l(dest_m);
        dest = d;
        key = k;
        paused = false;
        reset = true;
    }
    void pause() {
        std::lock_guard<std::mutex> l(dest_m);
        paused = true;
    }
    // Runs on the PipeWire thread, once per 5 ms chunk.
    void chunk(const float* pcm, uint64_t ts, bool disc) {
        sockaddr_in to;
        {
            std::lock_guard<std::mutex> l(dest_m);
            if (paused) return;
            to = dest;
            if (reset) {
                opus_encoder_ctl(enc, OPUS_RESET_STATE);
                cipher.set_key(key, true);   // (key.on false: plain)
                disc = true;
                reset = false;
            }
        }
        uint8_t pkt[fp::MAX_DATAGRAM];
        auto* h = reinterpret_cast<fp::AudioHeader*>(pkt);
        int n = opus_encode_float(enc, pcm, fp::AUDIO_FRAME, pkt + sizeof *h, int(sizeof pkt - sizeof *h - fp::MEDIA_TAG));
        if (n < 0) return;
        h->magic = fp::AUDIO_MAGIC;
        h->version = uint8_t(fp::PROTO_VERSION);
        h->channels = uint8_t(fp::AUDIO_CHANNELS);
        h->samples = uint16_t(fp::AUDIO_FRAME);
        h->seq = seq++;
        h->flags = (disc ? uint32_t(fp::AF_DISCONTINUITY) : 0u) | (cipher.on() ? uint32_t(fp::AF_ENCRYPTED) : 0u);
        h->host_ts_ns = ts;
        if (cipher.on()) {
            uint8_t tail[8];
            fp::audio_nonce_tail(h->seq, tail);
            if (!cipher.seal(tail, pkt, sizeof *h, pkt + sizeof *h, size_t(n))) return;
            n += int(fp::MEDIA_TAG);
        }
        if (sendto(udp, pkt, sizeof *h + size_t(n), 0, reinterpret_cast<const sockaddr*>(&to), sizeof to) < 0)
            send_errors++;
        packets++;
        bytes += sizeof *h + size_t(n);
        uint64_t now = fp::mono_ns();
        max_lag_ns = std::max(max_lag_ns, now > ts ? now - ts : 0);
        if (!tick) tick = now;
        if (now - tick >= 1000000000ull) {
            double span = double(now - tick) / 1e9;
            logf("{\"kind\":\"host_audio\",\"packets\":%llu,\"kbps\":%.0f,\"send_errors\":%llu,"
                 "\"discontinuities\":%llu,\"quantum\":%u,\"capture_lag_ms_max\":%.2f,\"anchor_err_ms\":%.2f}",
                 (unsigned long long)packets, double(bytes) * 8 / 1000 / span, (unsigned long long)send_errors,
                 (unsigned long long)capture.discontinuities.exchange(0), capture.last_quantum.load(),
                 double(max_lag_ns) / 1e6, capture.anchor_err_ms.load());
            tick = now;
            bytes = packets = send_errors = max_lag_ns = 0;
        }
    }
};

void release_frame(int ctl, uint64_t frame_id) {
    farpoint_release r{};
    r.frame_id = frame_id;
    ioctl(ctl, FARPOINT_IOC_RELEASE, &r);
}

void send_ctrl(Session& s, const std::string& line) {
    std::lock_guard<std::mutex> l(s.send_m);
    send_all(*s.ctrl, line + "\n");
}

// Splits one access unit into datagrams and sends it. Returns datagrams sent; counts errors.
uint64_t send_au(Session& sess, Stream& st, const uint8_t* data, size_t size, bool key, uint64_t host_ts,
                 uint32_t seq, uint64_t& send_errors) {
    static thread_local std::vector<uint8_t> dgram(fp::MAX_DATAGRAM);
    uint16_t count = uint16_t((size + fp::MAX_PAYLOAD - 1) / fp::MAX_PAYLOAD);
    fp::VideoHeader h{};
    h.magic = fp::VIDEO_MAGIC;
    h.version = fp::PROTO_VERSION;
    h.stream = uint8_t(st.id);
    h.flags = uint16_t((key ? fp::VF_KEYFRAME : 0) | (st.cipher.on() ? fp::VF_ENCRYPTED : 0));
    h.frame = st.frame_no++;
    h.count = count;
    h.frame_bytes = uint32_t(size);
    h.host_ts_ns = host_ts;
    h.output_seq = seq;
    for (uint16_t i = 0; i < count; ++i) {
        size_t off = size_t(i) * fp::MAX_PAYLOAD;
        size_t len = std::min(fp::MAX_PAYLOAD, size - off);
        h.index = i;
        std::memcpy(dgram.data(), &h, sizeof h);
        std::memcpy(dgram.data() + sizeof h, data + off, len);
        size_t total = sizeof h + len;
        if (st.cipher.on()) {   // payload encrypted in place, tag after it; the header authenticated
            uint64_t c0 = fp::mono_ns();
            uint8_t tail[8];
            fp::video_nonce_tail(h.stream, h.frame, h.index, tail);
            if (!st.cipher.seal(tail, dgram.data(), sizeof h, dgram.data() + sizeof h, len)) { send_errors++; continue; }
            total += fp::MEDIA_TAG;
            st.crypt_ns += fp::mono_ns() - c0;
        }
        if (sendto(sess.udp, dgram.data(), total, 0, reinterpret_cast<sockaddr*>(&sess.dest), sizeof sess.dest) < 0)
            send_errors++;
    }
    return count;
}

// GPU path encoder: newest converted NV12 frame -> h264_vaapi -> UDP.
void gpu_encoder_thread(Session& sess, Stream& st) {
    AVFrame* last = nullptr;          // kept to answer a keyframe request on a static screen
    uint32_t last_gen = 0;
    uint64_t last_ts = 0;
    uint32_t last_seq = 0;
    uint64_t tick = fp::mono_ns();
    uint64_t w_encoded = 0, w_bytes = 0, w_keyframes = 0, w_packets = 0, w_send_errors = 0;
    std::vector<double> w_encode_ms, w_convert_ms, w_latency_ms;
    while (sess.active && !g_stop) {
        AVFrame* nv = nullptr;
        uint32_t gen = 0;
        uint64_t ts = 0;
        uint32_t seq = 0;
        double conv_ms = 0;
        StagedFrame tr;                // trace fields of this frame
        {
            std::unique_lock<std::mutex> l(st.m);
            st.cv.wait_for(l, std::chrono::milliseconds(50), [&] { return st.gpu_staged || !sess.active || g_stop; });
            if (st.gpu_staged) {
                nv = st.gpu_staged;
                gen = st.gpu_staged_gen;
                st.gpu_staged = nullptr;
                ts = st.staged.ts_ns;
                seq = st.staged.seq;
                conv_ms = st.staged.readback_ms;
                st.staged.fresh = false;
                tr.got_ns = st.staged.got_ns; tr.conv0_ns = st.staged.conv0_ns; tr.conv1_ns = st.staged.conv1_ns;
                tr.import_ms = st.staged.import_ms; tr.sync_ms = st.staged.sync_ms;
                tr.source_cached = st.staged.source_cached;
            }
        }
        bool key = st.want_key.exchange(false);
        if (!nv && key && last && last_gen == st.gpu_gen) {
            nv = av_frame_clone(last);
            gen = last_gen;
            ts = last_ts;
            seq = last_seq;
        }
        if (!nv) {
            if (key) st.want_key = true;
        } else {
            std::shared_lock<std::shared_mutex> gl(st.gpu_m);
            if (gen == st.gpu_gen && st.gpu) {
                uint64_t e0 = fp::mono_ns();
                st.gpu->encode(nv, int64_t(ts / 1000000), key, [&](const uint8_t* data, size_t size, bool is_key) {
                    uint64_t e1 = fp::mono_ns();
                    w_packets += send_au(sess, st, data, size, is_key, ts, seq, w_send_errors);
                    if (sess.trace) {
                        uint64_t sent = fp::mono_ns();
                        std::lock_guard<std::mutex> tl(sess.trace_m);
                        // times in ms relative to the compositor's commit
                        auto rel = [&](uint64_t t) { return t ? double(int64_t(t - ts)) / 1e6 : -1.0; };
                        std::fprintf(sess.trace, "%d,%u,%llu,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%zu,%d,%d\n", st.id, seq,
                                     (unsigned long long)ts, rel(tr.got_ns), rel(tr.conv0_ns), rel(tr.conv1_ns),
                                     tr.import_ms, tr.sync_ms, rel(e0), rel(e1), rel(sent), size, int(is_key),
                                     int(tr.source_cached));
                    }
                    w_encoded++;
                    w_bytes += size;
                    w_keyframes += is_key;
                    w_encode_ms.push_back(double(fp::mono_ns() - e0) / 1e6);
                    w_convert_ms.push_back(conv_ms);
                    w_latency_ms.push_back(double(fp::mono_ns() - ts) / 1e6);
                });
            }
            if (last) av_frame_free(&last);
            last = nv;
            last_gen = gen;
            last_ts = ts;
            last_seq = seq;
        }
        uint64_t now = fp::mono_ns();
        if (now - tick >= 1000000000ull) {
            double span = double(now - tick) / 1e9;
            tick = now;
            logf("{\"kind\":\"host_stream\",\"stream\":%d,\"output\":%u,\"frames_in\":%llu,\"replaced\":%llu,"
                 "\"encoded\":%llu,\"fps\":%.2f,\"kbps\":%.0f,\"keyframes\":%llu,\"packets\":%llu,\"send_errors\":%llu,"
                 "\"cpu_readback\":false,\"gpu_convert_ms_p95\":%.2f,\"encoder\":\"h264_vaapi\",\"encode_ms_p50\":%.2f,"
                 "\"encode_ms_p95\":%.2f,\"commit_to_sent_ms_p50\":%.2f,\"commit_to_sent_ms_p95\":%.2f,"
                 "\"source_imports_reused\":%llu,\"source_imports_new\":%llu,\"encrypted\":%s,\"crypt_ms\":%.3f}",
                 st.id, st.output, (unsigned long long)st.frames_in.exchange(0),
                 (unsigned long long)st.replaced.exchange(0), (unsigned long long)w_encoded, double(w_encoded) / span,
                 double(w_bytes) * 8 / 1000 / span, (unsigned long long)w_keyframes, (unsigned long long)w_packets,
                 (unsigned long long)w_send_errors, pct(w_convert_ms, 0.95), pct(w_encode_ms, 0.5),
                 pct(w_encode_ms, 0.95), pct(w_latency_ms, 0.5), pct(w_latency_ms, 0.95),
                 (unsigned long long)st.src_hits.exchange(0), (unsigned long long)st.src_misses.exchange(0),
                 st.cipher.on() ? "true" : "false", double(st.crypt_ns.exchange(0)) / 1e6 / span);
            w_encoded = w_bytes = w_keyframes = w_packets = w_send_errors = 0;
            w_encode_ms.clear(); w_convert_ms.clear(); w_latency_ms.clear();
        }
    }
    if (last) av_frame_free(&last);
    std::lock_guard<std::mutex> l(st.m);
    if (st.gpu_staged) av_frame_free(&st.gpu_staged);
}

// --bitrate is for 1920x1080; other sizes get the same bits per pixel (2560x1440: 1.78x).
int bitrate_for(const Session& sess, uint32_t w, uint32_t h) {
    double scale = double(w) * double(h) / (1920.0 * 1080.0);
    return std::max(2, int(double(sess.bitrate_mbps) * scale + 0.5));
}

// GPU path, frame thread side: import + convert on the GPU, so the frame can be released at once.
void gpu_take_frame(Session& sess, Stream& st, const farpoint_frame& f, uint64_t got_ns) {
    {
        std::shared_lock<std::shared_mutex> gl(st.gpu_m);
        bool ok = st.gpu && st.gpu->width() == f.width && st.gpu->height() == f.height;
        gl.unlock();
        if (!ok) {
            std::unique_lock<std::shared_mutex> ul(st.gpu_m);
            auto enc = std::make_unique<fp::GpuEncoder>();
            std::string err;
            if (!enc->open(sess.render, f.width, f.height, bitrate_for(sess, f.width, f.height), &err)) {
                logf("{\"event\":\"error\",\"stream\":%d,\"what\":\"GPU encoder: %s\"}", st.id, err.c_str());
                st.gpu.reset();
                return;
            }
            st.gpu = std::move(enc);
            st.gpu_gen++;
            st.want_key = true;
            logf("{\"event\":\"encoder\",\"stream\":%d,\"codec\":\"h264_vaapi\",\"size\":\"%ux%u\","
                 "\"bitrate_mbps\":%d,\"device\":\"%s\",\"cpu_readback\":false}", st.id, f.width, f.height,
                 bitrate_for(sess, f.width, f.height), st.gpu->vendor().c_str());
        }
    }
    std::shared_lock<std::shared_mutex> gl(st.gpu_m);
    if (!st.gpu) return;
    fp::DmabufDesc d;
    d.fd = f.dmabuf_fd;
    d.width = f.width; d.height = f.height; d.fourcc = f.fourcc;
    d.pitch = f.pitch; d.offset = f.offset; d.modifier = f.modifier;
    uint64_t c0 = fp::mono_ns();
    std::string err;
    fp::GpuEncoder::ConvertTiming ct;
    AVFrame* nv = st.gpu->convert(d, &err, &ct);
    uint64_t c1 = fp::mono_ns();
    double conv_ms = double(c1 - c0) / 1e6;
    (ct.source_cached ? st.src_hits : st.src_misses)++;
    if (!nv) {
        static std::atomic<int> reported{0};
        if (reported++ < 5)
            logf("{\"event\":\"error\",\"stream\":%d,\"what\":\"GPU convert: %s (fourcc %08x modifier 0x%llx pitch %u)\"}",
                 st.id, err.c_str(), f.fourcc, (unsigned long long)f.modifier, f.pitch);
        return;
    }
    {
        std::lock_guard<std::mutex> l(st.m);
        if (st.gpu_staged) { av_frame_free(&st.gpu_staged); st.replaced++; }   // encoder behind: newest wins
        st.gpu_staged = nv;
        st.gpu_staged_gen = st.gpu_gen;
        st.staged.ts_ns = uint64_t(f.timestamp_ns);
        st.staged.seq = uint32_t(f.seq);
        st.staged.readback_ms = conv_ms;
        st.staged.got_ns = got_ns;
        st.staged.conv0_ns = c0;
        st.staged.conv1_ns = c1;
        st.staged.import_ms = ct.import_ms;
        st.staged.sync_ms = ct.sync_ms;
        st.staged.source_cached = ct.source_cached;
        st.staged.fresh = true;
        st.frames_in++;
    }
    st.cv.notify_one();
}

// GPU path: one convert thread per output, so one output's conversion never waits behind another's.
// Converts the newest driver frame, then hands the buffer back to farpoint-drm at once.
void gpu_convert_thread(Session& sess, Stream& st) {
    while (sess.active && !g_stop) {
        farpoint_frame f{};
        uint64_t got = 0;
        {
            std::unique_lock<std::mutex> l(st.m);
            st.raw_cv.wait_for(l, std::chrono::milliseconds(50), [&] { return st.raw_pending || !sess.active || g_stop; });
            if (!st.raw_pending) continue;
            f = st.raw;
            got = st.raw_got_ns;
            st.raw_pending = false;
        }
        gpu_take_frame(sess, st, f, got);
        close(f.dmabuf_fd);
        release_frame(sess.ctl, f.frame_id);
    }
    std::lock_guard<std::mutex> l(st.m);
    if (st.raw_pending) {
        close(st.raw.dmabuf_fd);
        release_frame(sess.ctl, st.raw.frame_id);
        st.raw_pending = false;
    }
}

void encoder_thread(Session& sess, Stream& st) {
    const AVCodec* codec = avcodec_find_encoder_by_name("libx264");
    AVCodecContext* ctx = nullptr;
    SwsContext* sws = nullptr;
    AVFrame* yuv = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    StagedFrame cur;
    uint32_t enc_w = 0, enc_h = 0, enc_fourcc = 0;
    uint64_t tick = fp::mono_ns();
    uint64_t w_encoded = 0, w_bytes = 0, w_keyframes = 0, w_packets = 0, w_send_errors = 0;
    std::vector<double> w_encode_ms, w_readback_ms, w_latency_ms;

    auto reinit = [&](uint32_t w, uint32_t h, uint32_t fourcc) {
        if (ctx) avcodec_free_context(&ctx);
        sws_freeContext(sws);
        ctx = avcodec_alloc_context3(codec);
        ctx->width = int(w);
        ctx->height = int(h);
        ctx->time_base = {1, 1000};          // timestamps in ms of host commit time
        ctx->framerate = {60, 1};
        ctx->pix_fmt = AV_PIX_FMT_YUV420P;
        ctx->bit_rate = int64_t(bitrate_for(sess, w, h)) * 1000000;
        ctx->rc_max_rate = ctx->bit_rate;
        ctx->rc_buffer_size = int(ctx->bit_rate / 60 * 2);   // ~2 frames of VBV: low latency
        ctx->gop_size = 600;
        ctx->max_b_frames = 0;
        ctx->thread_count = sess.threads;
        ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
        av_opt_set(ctx->priv_data, "preset", sess.preset.c_str(), 0);
        av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
        av_opt_set(ctx->priv_data, "forced-idr", "1", 0);
        av_opt_set(ctx->priv_data, "x264-params", "scenecut=0:repeat-headers=1:aud=1", 0);
        if (avcodec_open2(ctx, codec, nullptr) < 0) {
            logf("{\"event\":\"error\",\"stream\":%d,\"what\":\"avcodec_open2 libx264\"}", st.id);
            avcodec_free_context(&ctx);
            return false;
        }
        AVPixelFormat src = fourcc == DRM_FORMAT_XBGR8888 || fourcc == DRM_FORMAT_ABGR8888 ? AV_PIX_FMT_RGB0
                                                                                            : AV_PIX_FMT_BGR0;
        sws = sws_getContext(int(w), int(h), src, int(w), int(h), AV_PIX_FMT_YUV420P, SWS_POINT, nullptr, nullptr,
                             nullptr);
        av_frame_unref(yuv);
        yuv->format = AV_PIX_FMT_YUV420P;
        yuv->width = int(w);
        yuv->height = int(h);
        av_frame_get_buffer(yuv, 32);
        enc_w = w; enc_h = h; enc_fourcc = fourcc;
        st.want_key = true;
        logf("{\"event\":\"encoder\",\"stream\":%d,\"codec\":\"libx264\",\"preset\":\"%s\",\"size\":\"%ux%u\","
             "\"bitrate_mbps\":%d,\"cpu_encode\":true}", st.id, sess.preset.c_str(), w, h, bitrate_for(sess, w, h));
        return true;
    };

    while (sess.active && !g_stop) {
        bool have_new = false;
        {
            std::unique_lock<std::mutex> l(st.m);
            st.cv.wait_for(l, std::chrono::milliseconds(50),
                           [&] { return st.staged.fresh || !sess.active || g_stop; });
            if (st.staged.fresh) {
                std::swap(cur, st.staged);
                st.staged.fresh = false;
                have_new = true;
            }
        }
        // A keyframe request with no new frame (static desktop): re-encode the last one.
        bool key = st.want_key.exchange(false);
        if (!have_new && !(key && !cur.pixels.empty())) {
            if (key) st.want_key = true;       // nothing to encode yet; keep the request
        } else {
            if (cur.width != enc_w || cur.height != enc_h || cur.fourcc != enc_fourcc) {
                if (!reinit(cur.width, cur.height, cur.fourcc)) break;
                key = true;
                st.want_key = false;
            }
            uint64_t e0 = fp::mono_ns();
            const uint8_t* src[1] = {cur.pixels.data()};
            int src_stride[1] = {int(cur.width * 4)};
            av_frame_make_writable(yuv);
            sws_scale(sws, src, src_stride, 0, int(cur.height), yuv->data, yuv->linesize);
            yuv->pts = int64_t(cur.ts_ns / 1000000);
            yuv->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
            if (avcodec_send_frame(ctx, yuv) == 0) {
                while (avcodec_receive_packet(ctx, pkt) == 0) {
                    double enc_ms = ms_between(e0, fp::mono_ns());
                    bool is_key = pkt->flags & AV_PKT_FLAG_KEY;
                    w_packets += send_au(sess, st, pkt->data, size_t(pkt->size), is_key, cur.ts_ns, cur.seq, w_send_errors);
                    w_encoded++;
                    w_bytes += uint64_t(pkt->size);
                    w_keyframes += is_key;
                    w_encode_ms.push_back(enc_ms);
                    w_readback_ms.push_back(cur.readback_ms);
                    w_latency_ms.push_back(ms_between(cur.ts_ns, fp::mono_ns()));
                    av_packet_unref(pkt);
                }
            }
        }
        uint64_t now = fp::mono_ns();
        if (now - tick >= 1000000000ull) {
            double span = double(now - tick) / 1e9;
            tick = now;
            logf("{\"kind\":\"host_stream\",\"stream\":%d,\"output\":%u,\"frames_in\":%llu,\"replaced\":%llu,"
                 "\"encoded\":%llu,\"fps\":%.2f,\"kbps\":%.0f,\"keyframes\":%llu,\"packets\":%llu,\"send_errors\":%llu,"
                 "\"cpu_readback\":true,\"readback_ms_p95\":%.2f,\"cpu_encode\":true,\"encode_ms_p50\":%.2f,"
                 "\"encode_ms_p95\":%.2f,\"commit_to_sent_ms_p50\":%.2f,\"commit_to_sent_ms_p95\":%.2f,"
                 "\"encrypted\":%s,\"crypt_ms\":%.3f}",
                 st.id, st.output, (unsigned long long)st.frames_in.exchange(0),
                 (unsigned long long)st.replaced.exchange(0), (unsigned long long)w_encoded, double(w_encoded) / span,
                 double(w_bytes) * 8 / 1000 / span, (unsigned long long)w_keyframes, (unsigned long long)w_packets,
                 (unsigned long long)w_send_errors, pct(w_readback_ms, 0.95), pct(w_encode_ms, 0.5),
                 pct(w_encode_ms, 0.95), pct(w_latency_ms, 0.5), pct(w_latency_ms, 0.95),
                 st.cipher.on() ? "true" : "false", double(st.crypt_ns.exchange(0)) / 1e6 / span);
            w_encoded = w_bytes = w_keyframes = w_packets = w_send_errors = 0;
            w_encode_ms.clear(); w_readback_ms.clear(); w_latency_ms.clear();
        }
    }
    sws_freeContext(sws);
    avcodec_free_context(&ctx);
    av_frame_free(&yuv);
    av_packet_free(&pkt);
}

// Takes frames from farpoint-drm, copies each accepted output's frame out, releases it.
void frame_thread(Session& sess, int ctl) {
    std::set<std::pair<uint32_t, uint64_t>> seen_buffers;   // (output, buffer_id): logged once each
    while (sess.active && !g_stop) {
        pollfd p{ctl, POLLIN, 0};
        if (poll(&p, 1, 100) <= 0) continue;
        farpoint_frame f{};
        if (ioctl(ctl, FARPOINT_IOC_GET_FRAME, &f)) continue;
        if (seen_buffers.size() < 64 && seen_buffers.insert({f.output, f.buffer_id}).second)
            // imported: the compositor handed over its GPU's buffer (no copy, or a GPU copy); otherwise a
            // farpoint dumb buffer the compositor filled itself (KWin: CPU readback of each frame)
            logf("{\"event\":\"buffer\",\"output\":%u,\"buffer_id\":%llu,\"origin\":\"%s\",\"size\":\"%ux%u\","
                 "\"fourcc\":\"%.4s\",\"modifier\":\"0x%llx\",\"pitch\":%u}",
                 f.output, (unsigned long long)f.buffer_id,
                 (f.flags & FARPOINT_FRAME_IMPORTED) ? "imported" : "farpoint_dumb", f.width, f.height,
                 reinterpret_cast<const char*>(&f.fourcc), (unsigned long long)f.modifier, f.pitch);
        Stream* st = nullptr;
        for (auto& s : sess.streams) if (s->output == f.output) st = s.get();
        double rb_ms = 0;
        if (st && sess.gpu) {
            // hand it to the output's convert thread; a frame it hasn't started on yet is replaced
            farpoint_frame old{};
            bool had = false;
            {
                std::lock_guard<std::mutex> l(st->m);
                if (st->raw_pending) { old = st->raw; had = true; st->replaced++; }
                st->raw = f;
                st->raw_got_ns = fp::mono_ns();
                st->raw_pending = true;
            }
            st->raw_cv.notify_one();
            if (had) { close(old.dmabuf_fd); release_frame(ctl, old.frame_id); }
            continue;
        } else if (st) {
            // --- CPU readback (M2 in the guest; labelled) ---
            uint64_t r0 = fp::mono_ns();
            size_t len = size_t(f.offset) + size_t(f.pitch) * f.height;
            void* map = mmap(nullptr, len, PROT_READ, MAP_SHARED, f.dmabuf_fd, 0);
            if (map != MAP_FAILED) {
                dma_buf_sync sync{DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
                ioctl(f.dmabuf_fd, DMA_BUF_IOCTL_SYNC, &sync);
                std::lock_guard<std::mutex> l(st->m);
                StagedFrame& sf = st->staged;
                if (sf.fresh) st->replaced++;       // encoder fell behind: newest wins
                sf.pixels.resize(size_t(f.width) * f.height * 4);
                const uint8_t* src = static_cast<const uint8_t*>(map) + f.offset;
                for (uint32_t y = 0; y < f.height; ++y)
                    std::memcpy(&sf.pixels[size_t(y) * f.width * 4], src + size_t(y) * f.pitch, size_t(f.width) * 4);
                sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
                ioctl(f.dmabuf_fd, DMA_BUF_IOCTL_SYNC, &sync);
                munmap(map, len);
                rb_ms = ms_between(r0, fp::mono_ns());
                sf.width = f.width; sf.height = f.height; sf.fourcc = f.fourcc; sf.seq = uint32_t(f.seq);
                sf.mode_gen = f.mode_gen; sf.ts_ns = uint64_t(f.timestamp_ns); sf.readback_ms = rb_ms;
                sf.copied_ns = fp::mono_ns(); sf.fresh = true;
                st->frames_in++;
            }
            st->cv.notify_one();
        }
        close(f.dmabuf_fd);
        farpoint_release r{};
        r.frame_id = f.frame_id;
        ioctl(ctl, FARPOINT_IOC_RELEASE, &r);
    }
}

void handle_msg(Session& sess, Input& in, const fp::Msg& m) {
    if (m.type == "KEY") in.key(int(m.num("code")), int(m.num("value")));
    else if (m.type == "REL") in.rel(int(m.num("dx")), int(m.num("dy")));
    else if (m.type == "WHEEL") in.wheel(int(m.num("v")), int(m.num("h")));
    else if (m.type == "PING") send_ctrl(sess, "PONG t=" + m.get("t") + " h=" + std::to_string(fp::mono_ns()));
    else if (m.type == "KEYFRAME") {
        for (auto& s : sess.streams)
            if (s->id == int(m.num("stream", -1))) { s->want_key = true; s->cv.notify_one(); }
        logf("{\"event\":\"keyframe_request\",\"stream\":%lld,\"reason\":\"%s\"}", m.num("stream", -1),
             m.get("reason").c_str());
    } else if (m.type == "RELEASE_ALL") in.release_all(m.get("reason", "client").c_str());
    else if (m.type == "PHASE") {
        // Client phase lock: move this output's vblank timer so frames reach the client just
        // before its monitor's refresh. The driver slews it over the next frames.
        for (auto& s : sess.streams)
            if (s->id == int(m.num("stream", -1))) {
                farpoint_phase ph{s->output, int32_t(m.num("adjust_us") * 1000)};
                int rc = ioctl(sess.ctl, FARPOINT_IOC_ADJUST_PHASE, &ph);
                logf("{\"event\":\"phase_adjust\",\"stream\":%d,\"output\":%u,\"adjust_us\":%lld,\"ok\":%s}", s->id,
                     s->output, m.num("adjust_us"), rc == 0 ? "true" : "false");
            }
    }
    else if (m.type == "STATS") {
        std::string line = "{\"kind\":\"client_stream\"";
        for (auto& [k, v] : m.kv) line += ",\"" + k + "\":" + (v.find_first_not_of("-.0123456789") == std::string::npos && !v.empty() ? v : "\"" + v + "\"");
        logf("%s}", line.c_str());
    } else if (m.type == "BYE") {
        logf("{\"event\":\"bye\",\"reason\":\"%s\"}", m.get("reason").c_str());
        sess.active = false;
    }
}

struct HostConfig {
    int bitrate = 40, threads = 4;   // --bitrate: Mb/s at 1920x1080 (71 at 2560x1440)
    std::string preset = "ultrafast", encoder = "auto", render = "/dev/dri/renderD128";
    bool hotplug_session = false;   // outputs connected only while a session runs (workstation host)
    bool identity = true;           // virtual monitors present the client monitors' EDID identity
    bool native = true;             // virtual monitors take the client monitors' mode (else 1920x1080)
    std::string trace;              // --trace PATH: per-frame CSV (GPU path); "%s" in PATH -> session id
    int linger_s = 60;              // --linger S: keep a lost session's virtual monitors this long for a reconnect
    bool keep_monitors = true;      // (--hotplug-session) virtual monitors stay between sessions, unless a real
                                    // one is connected; --no-keep-monitors: only during a session
    std::string state_dir = "/var/lib/farpoint";   // --state DIR: identity, pairing code, paired clients
    std::string console_port;       // --console-port NAME: the recovery console (see ConsoleGuard)
};

// "modeline=clock,hd,hss,hse,ht,vd,vss,vse,vt,flags" (the client's KMS mode) -> farpoint_mode
bool parse_modeline(const std::string& s, uint32_t output, farpoint_mode& m) {
    unsigned v[10];
    if (std::sscanf(s.c_str(), "%u,%u,%u,%u,%u,%u,%u,%u,%u,%u", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6],
                    &v[7], &v[8], &v[9]) != 10)
        return false;
    m = farpoint_mode{};
    m.output = output;
    m.clock_khz = v[0];
    m.hdisplay = uint16_t(v[1]); m.hsync_start = uint16_t(v[2]); m.hsync_end = uint16_t(v[3]); m.htotal = uint16_t(v[4]);
    m.vdisplay = uint16_t(v[5]); m.vsync_start = uint16_t(v[6]); m.vsync_end = uint16_t(v[7]); m.vtotal = uint16_t(v[8]);
    m.flags = v[9];
    return true;
}

bool parse_edid_hex(const std::string& hex, uint8_t (&out)[128]) {
    if (hex.size() != 256) return false;
    for (size_t i = 0; i < 128; ++i) {
        unsigned b;
        if (std::sscanf(hex.c_str() + 2 * i, "%2x", &b) != 1) return false;
        out[i] = uint8_t(b);
    }
    return true;
}

// The recovery console (--console-port NAME, a real card's connector such as HDMI-A-1): a monitor the
// desktop never gets while Farpoint works, and that shows the text consoles, and the desktop whenever
// Farpoint doesn't. The real-monitor checks ignore it.
std::string g_console_port;

// "cardN-HDMI-A-1" is the console port, whatever N is this boot.
bool is_console_port(const std::string& sysfs_name) {
    size_t dash = sysfs_name.find('-');
    return !g_console_port.empty() && dash != std::string::npos && sysfs_name.compare(dash + 1, std::string::npos, g_console_port) == 0;
}

// A physical monitor with this identity (EDID bytes 8-17) connected to another card: the same monitor as
// a virtual one, back on this machine (the KVM switched while a session was still running). Returns the
// connector name, or "" if none.
std::string physical_twin(const uint8_t (&ident)[10]) {
    DIR* d = opendir("/sys/class/drm");
    if (!d) return "";
    std::string found;
    while (dirent* e = readdir(d)) {
        std::string name = e->d_name;
        size_t dash = name.find('-');
        if (name.rfind("card", 0) != 0 || dash == std::string::npos) continue;
        std::string base = "/sys/class/drm/" + name;
        char dev[PATH_MAX];
        if (realpath(("/sys/class/drm/" + name.substr(0, dash) + "/device").c_str(), dev) &&
            std::strstr(dev, "/faux/farpoint"))
            continue;                                   // farpoint's own outputs
        if (is_console_port(name)) continue;            // the recovery console
        std::ifstream st(base + "/status");
        std::string status;
        if (!(st >> status) || status != "connected") continue;
        std::ifstream ef(base + "/edid", std::ios::binary);
        char edid[128];
        if (!ef.read(edid, sizeof edid)) continue;
        if (std::memcmp(edid + 8, ident, sizeof ident) == 0) { found = name; break; }
    }
    closedir(d);
    return found;
}

// Any monitor connected to a real card (not farpoint's outputs): its connector name, or "".
std::string physical_monitor() {
    DIR* d = opendir("/sys/class/drm");
    if (!d) return "";
    std::string found;
    while (dirent* e = readdir(d)) {
        std::string name = e->d_name;
        size_t dash = name.find('-');
        if (name.rfind("card", 0) != 0 || dash == std::string::npos) continue;
        char dev[PATH_MAX];
        if (realpath(("/sys/class/drm/" + name.substr(0, dash) + "/device").c_str(), dev) &&
            std::strstr(dev, "/faux/farpoint"))
            continue;
        if (is_console_port(name)) continue;
        std::ifstream st("/sys/class/drm/" + name + "/status");
        std::string status;
        if (st >> status && status == "connected") { found = name; break; }
    }
    closedir(d);
    return found;
}

// The console port's sysfs status file on a real card, or "".
std::string console_status_path() {
    if (g_console_port.empty()) return "";
    DIR* d = opendir("/sys/class/drm");
    if (!d) return "";
    std::string found;
    while (dirent* e = readdir(d)) {
        std::string name = e->d_name;
        size_t dash = name.find('-');
        if (name.rfind("card", 0) != 0 || dash == std::string::npos || !is_console_port(name)) continue;
        char dev[PATH_MAX];
        if (realpath(("/sys/class/drm/" + name.substr(0, dash) + "/device").c_str(), dev) &&
            std::strstr(dev, "/faux/farpoint"))
            continue;
        found = "/sys/class/drm/" + name + "/status";
        break;
    }
    closedir(d);
    return found;
}

// Force the console port's status ("off" or "detect"). A forced status sends no hotplug event: the
// desktop (KWin) kept the hidden port as a screen until something else probed. A change event on the
// card makes it look again. Returns whether the status was written; *told, whether the event went out.
bool write_console_status(const std::string& path, const char* v, bool* told = nullptr) {
    int fd = path.empty() ? -1 : open(path.c_str(), O_WRONLY | O_CLOEXEC);
    bool ok = fd >= 0 && write(fd, v, std::strlen(v)) == ssize_t(std::strlen(v));
    if (fd >= 0) close(fd);
    bool sent = false;
    if (ok) {   // /sys/class/drm/cardN-PORT/status -> /sys/class/drm/cardN/uevent
        size_t dash = path.find('-', std::strlen("/sys/class/drm/"));
        int ue = open((path.substr(0, dash) + "/uevent").c_str(), O_WRONLY | O_CLOEXEC);
        sent = ue >= 0 && write(ue, "change", 6) == 6;
        if (ue >= 0) close(ue);
    }
    if (told) *told = sent;
    return ok;
}

// Any of farpoint's own outputs connected (virtual monitors on the desktop).
bool virtual_monitors_connected() {
    DIR* d = opendir("/sys/class/drm");
    if (!d) return false;
    bool any = false;
    while (dirent* e = readdir(d)) {
        std::string name = e->d_name;
        size_t dash = name.find('-');
        if (name.rfind("card", 0) != 0 || dash == std::string::npos) continue;
        char dev[PATH_MAX];
        if (!realpath(("/sys/class/drm/" + name.substr(0, dash) + "/device").c_str(), dev) ||
            !std::strstr(dev, "/faux/farpoint"))
            continue;
        std::ifstream st("/sys/class/drm/" + name + "/status");
        std::string status;
        if (st >> status && status == "connected") { any = true; break; }
    }
    closedir(d);
    return any;
}

// Is a graphical session (the desktop, or the login screen) the active one on seat0? A text console
// (Ctrl+Alt+F3) is not. logind's API, loaded at run time: no build dependency on libsystemd. Without
// it: assumed graphical (the console then lights only when Farpoint stops).
bool desktop_on_screen() {
    using seat_active_fn = int (*)(const char*, char**, uid_t*);
    using session_type_fn = int (*)(const char*, char**);
    static void* lib = dlopen("libsystemd.so.0", RTLD_NOW | RTLD_LOCAL);
    static auto seat_active = lib ? reinterpret_cast<seat_active_fn>(dlsym(lib, "sd_seat_get_active")) : nullptr;
    static auto session_type = lib ? reinterpret_cast<session_type_fn>(dlsym(lib, "sd_session_get_type")) : nullptr;
    if (!seat_active || !session_type) return true;
    char* session = nullptr;
    if (seat_active("seat0", &session, nullptr) < 0 || !session) return false;   // no active session: boot, a text login
    char* type = nullptr;
    bool graphical = session_type(session, &type) >= 0 && type &&
                     (!std::strcmp(type, "wayland") || !std::strcmp(type, "x11") || !std::strcmp(type, "mir"));
    std::free(session);
    std::free(type);
    return graphical;
}

// Keeps the console port off the desktop: its connector forced off (kernel: "off" in its sysfs status,
// so it reads disconnected to everyone) while virtual monitors are connected and the desktop is on
// screen; "detect" (normal) otherwise: a text console switched to, the virtual monitors gone, the host
// stopping. Before any virtual monitor disconnects, show() brings the console back first, so the desktop
// never finds itself without a monitor. If the host never starts, or dies, the port stays (or goes back,
// through the service's ExecStopPost: farpoint-host --release-console) normal: the desktop moves onto it.
class ConsoleGuard {
public:
    void start() {
        path_ = console_status_path();
        if (g_console_port.empty()) return;
        void* sd = dlopen("libsystemd.so.0", RTLD_NOW | RTLD_LOCAL);   // for desktop_on_screen()
        logf("{\"event\":\"console_port\",\"port\":\"%s\",\"found\":%s,\"follows_text_consoles\":%s}",
             g_console_port.c_str(), path_.empty() ? "false" : "true", sd && dlsym(sd, "sd_seat_get_active") ? "true" : "false");
        if (path_.empty()) return;
        th_ = std::thread([this] {
            while (!stop_) {
                update();
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        });
    }
    // Before a virtual monitor disconnects: the console back at once, and kept for a moment.
    void show() {
        std::lock_guard<std::mutex> l(m_);
        hold_until_ns_ = fp::mono_ns() + 2000000000ull;
        set(false, "virtual monitors disconnecting");
    }
    void finish() {
        stop_ = true;
        if (th_.joinable()) th_.join();
        std::lock_guard<std::mutex> l(m_);
        set(false, "host stopping");
    }
private:
    void update() {
        bool virt = virtual_monitors_connected();
        bool desk = desktop_on_screen();
        std::lock_guard<std::mutex> l(m_);
        if (fp::mono_ns() < hold_until_ns_) return;
        set(virt && desk, !virt ? "no virtual monitors" : desk ? "desktop on screen" : "text console");
    }
    void set(bool off, const char* why) {
        if (path_.empty() || state_ == int(off)) return;
        bool told = false;
        bool ok = write_console_status(path_, off ? "off" : "detect", &told);
        logf("{\"event\":\"console_port\",\"port\":\"%s\",\"%s\":\"%s\",\"ok\":%s,\"desktop_told\":%s}", g_console_port.c_str(),
             off ? "hidden" : "shown", why, ok ? "true" : "false", told ? "true" : "false");
        state_ = ok ? int(off) : -1;
    }
    std::mutex m_;
    std::string path_;
    int state_ = -1;   // unknown at start: the first update writes either way
    uint64_t hold_until_ns_ = 0;
    std::atomic<bool> stop_{false};
    std::thread th_;
};
ConsoleGuard g_console;

// Every connect and disconnect of a virtual monitor: the console comes back before one goes.
int set_connected(int ctl, const farpoint_connect& c) {
    if (!c.connected) g_console.show();
    return ioctl(ctl, FARPOINT_IOC_SET_CONNECTED, &c);
}

// Gives output `st` the client monitor's identity and mode (falls back to a 1920x1080 timing at its refresh).
// Returns the mode the desktop will be offered as preferred, for the STREAM line.
// Disconnects a virtual monitor and gives it back the farpoint identity (for the next client).
void release_output(int ctl, unsigned output) {
    farpoint_connect c{output, 0};
    set_connected(ctl, c);
    farpoint_identity id{};
    id.output = output;
    id.reset = 1;
    ioctl(ctl, FARPOINT_IOC_SET_IDENTITY, &id);
}

// Virtual monitors connected without a session.
//   Lingering: a session lost without a goodbye (network drop, client crash, silence) keeps its monitors
//   for cfg.linger_s, and its audio sink (paused). The same client reconnecting with the same monitors
//   resumes on them: nothing is hotplugged, so the desktop keeps its layout, windows and audio.
//   Idle (cfg.keep_monitors): after a session, and from boot in the last session's layout, the monitors
//   stay connected while no real monitor is, so the desktop always has one (apps such as Steam can't
//   create windows on a desktop without monitors). Nothing is captured or encoded; the desktop puts them
//   in standby. A client with the same monitors takes them as they are.
struct Linger {
    bool active = false;
    bool idle = false;             // no deadline, no audio: any client with the same monitors takes them
    in_addr peer{};
    std::string key;               // the client's monitors (modes, identities): resume only on a match
    struct Out {
        unsigned output = 0;
        uint32_t w = 0, h = 0, mhz = 0;
        bool has_ident = false;
        uint8_t ident[10] = {};
    };
    std::vector<Out> outs;
    std::unique_ptr<AudioSender> audio;
    uint64_t since_ns = 0, deadline_ns = 0;
};
Linger g_linger;

// While a real monitor is connected, the kept monitors' outputs are disconnected but stay configured
// (identity, mode): armed. The moment the last real monitor goes (the KVM switching away), each is
// connected with a single ioctl. The host has the kernel's hotplug event before the desktop does (the
// desktop hears through udev, after its rules), so the desktop sees the virtual monitors arrive with
// the real ones' leaving and never finds itself without a monitor.
struct Armed {
    bool active = false;
    std::string key;
    std::vector<Linger::Out> outs;
};
Armed g_armed;

std::string monitors_key(const std::vector<fp::Msg>& monitors) {
    std::string k;
    for (auto& m : monitors)
        k += m.get("index") + " " + m.get("w") + "x" + m.get("h") + " " + m.get("modeline") + " " + m.get("edid") + ";";
    return k;
}

void end_linger(const char* why, const std::string& detail = "") {
    if (!g_linger.active) return;
    int ctl = open("/dev/farpoint-ctl", O_RDWR | O_CLOEXEC);
    if (ctl >= 0) {
        for (auto& o : g_linger.outs) release_output(ctl, o.output);
        close(ctl);
    }
    g_linger.audio.reset();
    g_linger.idle = false;
    logf("{\"event\":\"linger_end\",\"why\":\"%s\",\"detail\":\"%s\",\"after_s\":%.1f,\"outputs_released\":%s}", why,
         detail.c_str(), double(fp::mono_ns() - g_linger.since_ns) / 1e9, ctl >= 0 ? "true" : "false");
    g_linger.active = false;
    g_linger.outs.clear();
}

// Kept monitors -> armed (a real monitor is connected): disconnected, configuration kept.
void arm_kept(const char* why, const std::string& detail) {
    if (!g_linger.active) return;
    int ctl = open("/dev/farpoint-ctl", O_RDWR | O_CLOEXEC);
    if (ctl < 0) { end_linger(why, detail); return; }
    for (auto& o : g_linger.outs) {
        farpoint_connect c{o.output, 0};
        set_connected(ctl, c);
    }
    close(ctl);
    g_armed.active = true;
    g_armed.key = g_linger.key;
    g_armed.outs = g_linger.outs;
    logf("{\"event\":\"monitors_armed\",\"why\":\"%s\",\"detail\":\"%s\",\"outputs\":%zu}", why, detail.c_str(),
         g_armed.outs.size());
    g_linger.audio.reset();
    g_linger.active = false;
    g_linger.idle = false;
    g_linger.outs.clear();
}

// Armed -> kept (connected, idle): the last real monitor went. event_ns: when its hotplug event came.
bool connect_armed(uint64_t event_ns) {
    if (!g_armed.active) return false;
    int ctl = open("/dev/farpoint-ctl", O_RDWR | O_CLOEXEC);
    if (ctl < 0) return false;
    for (auto& o : g_armed.outs) {
        farpoint_connect c{o.output, 1};
        set_connected(ctl, c);
    }
    uint64_t done = fp::mono_ns();
    close(ctl);
    g_linger.active = true;
    g_linger.idle = true;
    g_linger.peer = in_addr{};
    g_linger.key = g_armed.key;
    g_linger.outs = g_armed.outs;
    g_linger.audio.reset();
    g_linger.since_ns = done;
    g_armed.active = false;
    g_armed.outs.clear();
    logf("{\"event\":\"monitors_kept\",\"why\":\"last real monitor gone\",\"outputs\":%zu,\"us_after_event\":%llu}",
         g_linger.outs.size(), (unsigned long long)((done - event_ns) / 1000));
    return true;
}

// Reads all pending kernel uevents; true if any was a DRM (connector) change.
bool drain_uevents(int fd) {
    bool drm = false;
    if (fd < 0) return false;
    char ev[4096];
    for (ssize_t len; (len = recv(fd, ev, sizeof ev - 1, 0)) > 0;) {
        ev[len] = 0;
        for (ssize_t i = 0; i < len; i += ssize_t(std::strlen(ev + i)) + 1)
            if (std::strcmp(ev + i, "SUBSYSTEM=drm") == 0) drm = true;
    }
    return drm;
}

void configure_output(int ctl, const HostConfig& cfg, unsigned output, const fp::Msg& mon, uint32_t& w,
                      uint32_t& h, uint32_t& mhz) {
    uint8_t edid[128];
    if (cfg.identity && parse_edid_hex(mon.get("edid"), edid)) {
        farpoint_identity id{};
        id.output = output;
        std::memcpy(id.edid, edid, sizeof edid);
        if (ioctl(ctl, FARPOINT_IOC_SET_IDENTITY, &id) == 0)
            logf("{\"event\":\"identity\",\"output\":%u,\"vendor\":\"%c%c%c\",\"product\":%u,\"serial\":\"%08x\","
                 "\"model\":\"%s\"}", output, '@' + ((edid[8] >> 2) & 31), '@' + (((edid[8] & 3) << 3) | (edid[9] >> 5)),
                 '@' + (edid[9] & 31), unsigned(edid[10] | edid[11] << 8),
                 unsigned(edid[12] | edid[13] << 8 | edid[14] << 16 | uint32_t(edid[15]) << 24), mon.get("model").c_str());
        else
            logf("{\"event\":\"warning\",\"what\":\"SET_IDENTITY output %u: %s (driver too old?)\"}", output,
                 std::strerror(errno));
    }
    farpoint_mode m{};
    if (cfg.native && parse_modeline(mon.get("modeline"), output, m)) {
        if (ioctl(ctl, FARPOINT_IOC_SET_MODE, &m) == 0) {
            logf("{\"event\":\"timing\",\"output\":%u,\"mode\":\"%ux%u\",\"requested_mhz\":%lld,\"edid_mhz\":%u}",
                 output, m.hdisplay, m.vdisplay, mon.num("mhz", 0), m.refresh_mhz);
            w = m.hdisplay; h = m.vdisplay; mhz = m.refresh_mhz;
            return;
        }
        logf("{\"event\":\"warning\",\"what\":\"SET_MODE output %u %ux%u: %s; using 1920x1080\"}", output,
             m.hdisplay, m.vdisplay, std::strerror(errno));
    }
    // Match the client monitor's refresh at 1920x1080, so presentation doesn't drift (59.951 vs 60.000 Hz).
    long long want_mhz = mon.num("mhz", 0);
    if (want_mhz >= 24000 && want_mhz <= 75000) {
        farpoint_timing t{output, 1920, 1080, uint32_t(want_mhz)};
        if (ioctl(ctl, FARPOINT_IOC_SET_TIMING, &t) == 0) {
            logf("{\"event\":\"timing\",\"output\":%u,\"mode\":\"1920x1080\",\"requested_mhz\":%lld,\"edid_mhz\":%u}",
                 output, want_mhz, t.refresh_mhz);
            w = 1920; h = 1080; mhz = t.refresh_mhz;
        } else {
            logf("{\"event\":\"warning\",\"what\":\"SET_TIMING output %u failed\"}", output);
        }
    }
}

// The last session's monitors (its MONITOR lines) in <state>/monitors: the layout the virtual monitors
// keep between sessions and get at boot.
void save_layout(const HostConfig& cfg, const std::vector<std::string>& lines) {
    std::string path = cfg.state_dir + "/monitors", tmp = path + ".tmp";
    {
        std::ofstream f(tmp);
        for (auto& l : lines) f << l << "\n";
        if (!f) return;
    }
    rename(tmp.c_str(), path.c_str());
}

std::vector<fp::Msg> load_layout(const HostConfig& cfg) {
    std::vector<fp::Msg> out;
    std::ifstream f(cfg.state_dir + "/monitors");
    for (std::string l; std::getline(f, l);) {
        fp::Msg m = fp::parse_msg(l);
        if (m.type == "MONITOR") out.push_back(m);
    }
    return out;
}

// Disconnects every virtual monitor (farpoint-host --release-monitors, e.g. before uninstalling).
void release_all_outputs() {
    int ctl = open("/dev/farpoint-ctl", O_RDWR | O_CLOEXEC);
    if (ctl < 0) return;
    farpoint_info info{};
    if (ioctl(ctl, FARPOINT_IOC_INFO, &info) == 0)
        for (unsigned i = 0; i < info.num_outputs; ++i)
            if (info.outputs[i].connected) release_output(ctl, i);
    close(ctl);
}

// Idle virtual monitors in the saved layout (see Linger). Outputs already connected (kept by the previous
// run of the host, or by the boot step) are taken as they are. connect=false (a real monitor is
// connected): armed instead, configured but disconnected. False without a saved layout or driver.
bool keep_saved_layout(const HostConfig& cfg, const char* why, bool connect = true) {
    std::vector<fp::Msg> mons = load_layout(cfg);
    if (mons.empty()) return false;
    int ctl = open("/dev/farpoint-ctl", O_RDWR | O_CLOEXEC);
    if (ctl < 0) return false;
    farpoint_info info{};
    if (ioctl(ctl, FARPOINT_IOC_INFO, &info) != 0) { close(ctl); return false; }
    g_linger.outs.clear();
    unsigned adopted = 0;
    for (size_t i = 0; i < mons.size() && i < info.num_outputs; ++i) {
        Linger::Out o;
        o.output = unsigned(i);
        const farpoint_output_info& oi = info.outputs[i];
        o.w = oi.width; o.h = oi.height; o.mhz = oi.refresh_mhz;
        uint8_t edid[128];
        if (cfg.identity && parse_edid_hex(mons[i].get("edid"), edid)) {
            o.has_ident = true;
            std::memcpy(o.ident, edid + 8, sizeof o.ident);
        }
        if (oi.connected && connect) {
            farpoint_mode m{};
            if (cfg.native && parse_modeline(mons[i].get("modeline"), o.output, m) && m.htotal && m.vtotal) {
                o.w = m.hdisplay; o.h = m.vdisplay;
                o.mhz = uint32_t(uint64_t(m.clock_khz) * 1000000ull / (uint64_t(m.htotal) * m.vtotal));
            }
            adopted++;
        } else {
            farpoint_connect c{o.output, connect ? 1u : 0u};
            if (!connect && oi.connected) set_connected(ctl, c);
            configure_output(ctl, cfg, o.output, mons[i], o.w, o.h, o.mhz);
            if (connect) set_connected(ctl, c);
        }
        g_linger.outs.push_back(o);
    }
    for (unsigned i = unsigned(mons.size()); i < info.num_outputs; ++i)   // leftovers beyond the layout
        if (info.outputs[i].connected) release_output(ctl, i);
    close(ctl);
    if (!connect) {
        g_armed.active = true;
        g_armed.key = monitors_key(mons);
        g_armed.outs = std::move(g_linger.outs);
        g_linger.outs.clear();
        logf("{\"event\":\"monitors_armed\",\"why\":\"%s\",\"detail\":\"\",\"outputs\":%zu}", why, g_armed.outs.size());
        return true;
    }
    g_linger.active = true;
    g_linger.idle = true;
    g_linger.peer = in_addr{};
    g_linger.key = monitors_key(mons);
    g_linger.audio.reset();
    g_linger.since_ns = fp::mono_ns();
    logf("{\"event\":\"monitors_kept\",\"why\":\"%s\",\"outputs\":%zu,\"already_connected\":%u}", why,
         g_linger.outs.size(), adopted);
    return true;
}

// ---------------------------------------------------------------- pairing

// <state>/pairing-code (root only): created on first use.
std::string pairing_code(const std::string& dir, bool renew = false) {
    return fp::load_or_create_pairing_code(dir + "/pairing-code", renew);
}

// <state>/clients: one paired client per line, "<fingerprint> <name>".
struct PairedClient { std::string fpr, name; };
std::vector<PairedClient> load_clients(const std::string& dir) {
    std::vector<PairedClient> v;
    std::istringstream is(fp::read_file(dir + "/clients"));
    for (std::string line; std::getline(is, line);) {
        size_t sp = line.find(' ');
        if (line.empty() || line[0] == '#' || sp == std::string::npos) continue;
        v.push_back({line.substr(0, sp), line.substr(sp + 1)});
    }
    return v;
}
bool save_clients(const std::string& dir, const std::vector<PairedClient>& v) {
    std::string text = "# Farpoint clients paired with this host: <certificate SHA-256> <name>\n";
    for (auto& c : v) text += c.fpr + " " + c.name + "\n";
    return fp::write_file(dir + "/clients", text, 0600);
}
const PairedClient* find_client(const std::vector<PairedClient>& v, const std::string& fpr) {
    for (auto& c : v) if (c.fpr == fpr) return &c;
    return nullptr;
}

std::string host_name() {
    char hn[256] = "farpoint-host";
    gethostname(hn, sizeof hn);
    return hn;
}

// The MAC address of the interface this host uses to reach `to` (for the client's Wake-on-LAN): the
// kernel's route choice, so the wired port even with Wi-Fi on the same network. "-" if unknown.
std::string mac_toward(in_addr to) {
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    sockaddr_in d{};
    d.sin_family = AF_INET;
    d.sin_port = htons(9);
    d.sin_addr = to;
    sockaddr_in local{};
    socklen_t ll = sizeof local;
    bool ok = s >= 0 && connect(s, reinterpret_cast<sockaddr*>(&d), sizeof d) == 0 &&
              getsockname(s, reinterpret_cast<sockaddr*>(&local), &ll) == 0;
    if (s >= 0) close(s);
    if (!ok) return "-";
    std::string mac = "-";
    ifaddrs* ifs = nullptr;
    if (getifaddrs(&ifs) != 0) return mac;
    for (ifaddrs* i = ifs; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        if (reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr.s_addr != local.sin_addr.s_addr) continue;
        std::ifstream f(std::string("/sys/class/net/") + i->ifa_name + "/address");
        std::string m;
        if (f >> m && m != "00:00:00:00:00:00") mac = m;
        break;
    }
    freeifaddrs(ifs);
    return mac;
}

// Discovery (UDP, the control port's number): Farstation's machine list asks "FARPOINT_DISCOVER v=2" by
// broadcast; the host answers the asker with who it is and whether it's free. Nothing secret: the key is
// what pairing pins anyway.
std::atomic<const char*> g_host_state{"idle"};   // idle | busy (a session runs)
void answer_discovery(int fd, const fp::Identity& id, int port) {
    char buf[512];
    sockaddr_in from{};
    socklen_t fl = sizeof from;
    ssize_t n;
    while ((n = recvfrom(fd, buf, sizeof buf - 1, MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&from), &fl)) > 0) {
        buf[n] = 0;
        fp::Msg m = fp::parse_msg(std::string(buf, size_t(n)));
        if (m.type != "FARPOINT_DISCOVER") continue;
        std::string reply = "FARPOINT_HOST v=" + std::to_string(fp::PROTO_VERSION) + " name=" + host_name() +
                            " key=" + id.fingerprint + " mac=" + mac_toward(from.sin_addr) + " port=" +
                            std::to_string(port) + " state=" + g_host_state.load() + " os=linux";
        sendto(fd, reply.data(), reply.size(), 0, reinterpret_cast<sockaddr*>(&from), fl);
        fl = sizeof from;
    }
}
int g_disc = -1;            // the discovery socket (answered from both the idle and the session loop)
const fp::Identity* g_id = nullptr;
int g_port = 0;

// PAIR from a client (new, or already paired and pairing again, e.g. after forgetting this host): check
// the proof, record the client, prove the code back.
void handle_pair(fp::TlsConn& conn, const fp::Msg& m, const std::string& peer_s, in_addr peer, const HostConfig& cfg,
                 const fp::Identity& id) {
    std::string code = pairing_code(cfg.state_dir);
    std::string name = m.get("name", "unnamed");
    for (char& c : name) if (c == '\n' || c == '\r') c = ' ';
    std::string want = fp::pairing_proof(code, "client", id.fingerprint, conn.peer_fingerprint);
    if (code.empty() || !fp::proof_equal(want, m.get("proof"))) {
        logf("{\"event\":\"pairing_failed\",\"peer\":\"%s\",\"name\":\"%s\"}", peer_s.c_str(), name.c_str());
        sleep(2);   // no fast guessing (the code has ~80 bits anyway)
        conn.write_all("BYE reason=pairing_failed\n");
        return;
    }
    std::vector<PairedClient> clients = load_clients(cfg.state_dir);
    if (!find_client(clients, conn.peer_fingerprint)) clients.push_back({conn.peer_fingerprint, name});
    if (!save_clients(cfg.state_dir, clients)) {
        conn.write_all("BYE reason=host_error\n");
        logf("{\"event\":\"error\",\"what\":\"cannot write %s/clients\"}", cfg.state_dir.c_str());
        return;
    }
    conn.write_all("PAIRED name=" + host_name() + " mac=" + mac_toward(peer) + " proof=" +
                   fp::pairing_proof(code, "host", id.fingerprint, conn.peer_fingerprint) + "\n");
    logf("{\"event\":\"paired\",\"peer\":\"%s\",\"name\":\"%s\",\"client_key\":\"%s\"}", peer_s.c_str(), name.c_str(),
         fp::short_fingerprint(conn.peer_fingerprint).c_str());
}

// Spaces and % percent-encoded: a control message value is one token.
std::string token(const std::string& in) {
    std::string out;
    for (char c : in) {
        if (c == ' ' || c == '%' || c == '\n' || c == '=') { char b[4]; std::snprintf(b, sizeof b, "%%%02X", unsigned(uint8_t(c))); out += b; }
        else out += c;
    }
    return out;
}

// What blocks a shutdown right now: logind's block-mode inhibitors covering "shutdown", as "who: why".
// (Delay inhibitors, an app saving its state, logind honours by itself for a few seconds.)
std::vector<std::string> shutdown_blockers() {
    std::vector<std::string> out;
    FILE* p = popen("busctl call org.freedesktop.login1 /org/freedesktop/login1 org.freedesktop.login1.Manager "
                    "ListInhibitors 2>/dev/null", "r");
    if (!p) return out;
    std::string text;
    char buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, p)) > 0;) text.append(buf, n);
    pclose(p);
    // a(ssssuu) N "what" "who" "why" "mode" uid pid ...: the quoted strings, four per inhibitor
    std::vector<std::string> q;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '"') continue;
        std::string v;
        for (++i; i < text.size() && text[i] != '"'; ++i) {
            if (text[i] == '\\' && i + 1 < text.size()) ++i;
            v += text[i];
        }
        q.push_back(v);
    }
    for (size_t i = 0; i + 3 < q.size(); i += 4)
        if (q[i].find("shutdown") != std::string::npos && q[i + 3] == "block") out.push_back(q[i + 1] + ": " + q[i + 2]);
    return out;
}

// COMMAND action=shutdown|restart [force=1] from a paired client (the machine chooser): power control
// without a session. Answers DONE ok=1, or ok=0 with what= (and blocked=1 if an app blocks shutdown and
// force wasn't given), then hands the request to systemd.
void handle_command(fp::TlsConn& conn, const fp::Msg& m, const std::string& peer_s) {
    std::string action = m.get("action");
    bool force = m.num("force", 0) != 0;
    const char* verb = action == "shutdown" ? "poweroff" : action == "restart" ? "reboot" : nullptr;
    if (!verb) {
        conn.write_all("DONE ok=0 what=" + token("unknown command " + action) + "\n");
        return;
    }
    if (!force) {
        std::vector<std::string> b = shutdown_blockers();
        if (!b.empty()) {
            std::string what;
            for (auto& x : b) what += (what.empty() ? "" : "; ") + x;
            conn.write_all("DONE ok=0 blocked=1 what=" + token(what) + "\n");
            logf("{\"event\":\"command\",\"peer\":\"%s\",\"action\":\"%s\",\"blocked\":true}", peer_s.c_str(), action.c_str());
            return;
        }
    }
    logf("{\"event\":\"command\",\"peer\":\"%s\",\"action\":\"%s\",\"force\":%s}", peer_s.c_str(), action.c_str(),
         force ? "true" : "false");
    conn.write_all("DONE ok=1\n");
    conn.close();
    // --no-block: queued; logind still gives delay inhibitors (apps saving) their few seconds.
    std::string cmd = std::string("systemctl --no-block ") + verb + " --check-inhibitors=no";
    if (std::system(cmd.c_str()) != 0) logf("{\"event\":\"error\",\"what\":\"%s failed\"}", cmd.c_str());
}

// An unpaired client: it may pair (PAIR with a valid proof), else it's turned away.
void serve_unpaired(fp::TlsConn& conn, const std::string& peer_s, in_addr peer, const HostConfig& cfg,
                    const fp::Identity& id) {
    std::string line;
    if (!conn.read_line(line, 5000)) return;
    fp::Msg m = fp::parse_msg(line);
    if (m.type == "PAIR") { handle_pair(conn, m, peer_s, peer, cfg, id); return; }
    conn.write_all("BYE reason=not_paired\n");
    logf("{\"event\":\"refused\",\"peer\":\"%s\",\"why\":\"not paired\",\"client_key\":\"%s\"}", peer_s.c_str(),
         fp::short_fingerprint(conn.peer_fingerprint).c_str());
}

// A connection after its TLS handshake from a paired client, with its first line (what it's for) read.
struct Incoming {
    std::unique_ptr<fp::TlsConn> conn;
    sockaddr_in peer{};
    std::string first;
};
SSL_CTX* g_tls = nullptr;

// Serves one client. Returns a connection to serve next (the same client reconnecting while this session
// still ran, its address in next_peer), or -1.
// (in next: the same client connecting again, which replaces this session)
void run_session(fp::TlsConn& ctrl, const sockaddr_in& peer, const HostConfig& cfg, int ls, int uevents, Incoming& next,
                 const std::string& pre) {
    Session sess;
    int bitrate = cfg.bitrate, threads = cfg.threads;
    const std::string& preset = cfg.preset;
    sess.render = cfg.render;
    if (cfg.encoder != "x264") {
        fp::GpuEncoder probe;
        std::string err;
        sess.gpu = probe.open(cfg.render, 1920, 1080, bitrate, &err);
        if (!sess.gpu) {
            logf("{\"event\":\"%s\",\"what\":\"VAAPI encode unavailable (%s); using x264\"}",
                 cfg.encoder == "vaapi" ? "error" : "warning", err.c_str());
            if (cfg.encoder == "vaapi") { send_all(ctrl, "BYE reason=no-encoder\n"); return; }
        }
    }
    sess.ctrl = &ctrl;
    sess.bitrate_mbps = bitrate;
    struct TraceCloser { FILE*& f; ~TraceCloser() { if (f) std::fclose(f); f = nullptr; } } trace_closer{sess.trace};
    sess.preset = preset;
    sess.threads = threads;
    char peer_s[64];
    inet_ntop(AF_INET, &peer.sin_addr, peer_s, sizeof peer_s);
    uint64_t session_id = fp::mono_ns() & 0xFFFFFFFFFFull;
    logf("{\"event\":\"connect\",\"peer\":\"%s\",\"session\":\"%llx\"}", peer_s, (unsigned long long)session_id);
    if (!cfg.trace.empty() && sess.gpu) {
        std::string path = cfg.trace;
        char sid[32];
        std::snprintf(sid, sizeof sid, "%llx", (unsigned long long)session_id);
        if (size_t at = path.find("%s"); at != std::string::npos) path.replace(at, 2, sid);
        sess.trace = std::fopen(path.c_str(), "w");
        if (sess.trace) {
            std::fprintf(sess.trace, "stream,seq,commit_ns,got_ms,conv_start_ms,conv_end_ms,import_ms,conv_sync_ms,"
                                     "enc_start_ms,enc_end_ms,sent_ms,bytes,key,source_cached\n");
            logf("{\"event\":\"trace\",\"path\":\"%s\"}", path.c_str());
        }
    }

    // --- handshake ---
    fp::LineReader rd;
    rd.feed(pre.data(), pre.size());
    std::vector<fp::Msg> monitors;
    std::vector<std::string> monitor_lines;   // as sent: saved as the layout kept between sessions
    fp::Msg hello;
    bool ready = false;
    char buf[4096];
    for (std::string line; !ready && rd.next(line);) {   // what was read before the session started
        fp::Msg m = fp::parse_msg(line);
        if (m.type == "HELLO") hello = m;
        else if (m.type == "MONITOR") { monitors.push_back(m); monitor_lines.push_back(line); }
        else if (m.type == "READY") ready = true;
    }
    while (!ready && !g_stop) {
        ssize_t n = ctrl.read(buf, sizeof buf);
        if (n == -2) {
            pollfd p{ctrl.fd, POLLIN, 0};
            if (poll(&p, 1, 10000) <= 0) { logf("{\"event\":\"error\",\"what\":\"handshake timeout\"}"); return; }
            continue;
        }
        if (n <= 0) return;
        rd.feed(buf, size_t(n));
        std::string line;
        while (rd.next(line)) {
            fp::Msg m = fp::parse_msg(line);
            if (m.type == "PAIR") {   // a paired client pairing again (it forgot this host): not a session
                handle_pair(ctrl, m, peer_s, peer.sin_addr, cfg, *g_id);
                return;
            }
            if (m.type == "HELLO") hello = m;
            else if (m.type == "MONITOR") { monitors.push_back(m); monitor_lines.push_back(line); }
            else if (m.type == "READY") ready = true;
        }
    }
    if (hello.num("version") != fp::PROTO_VERSION) {
        send_all(ctrl, "BYE reason=version\n");
        logf("{\"event\":\"error\",\"what\":\"protocol version %lld\"}", hello.num("version"));
        return;
    }
    // Virtual monitors already connected with these monitors' identities and modes (idle, or a lost
    // session's): taken as they are, nothing hotplugged. The same client back after a lost session also
    // resumes its audio.
    std::string key = monitors_key(monitors);
    bool reuse = g_linger.active && g_linger.key == key;
    bool resume = reuse && !g_linger.idle && g_linger.peer.s_addr == peer.sin_addr.s_addr;
    if (cfg.hotplug_session) save_layout(cfg, monitor_lines);
    g_armed.active = false;   // this session configures the outputs itself
    g_armed.outs.clear();

    int ctl = open("/dev/farpoint-ctl", O_RDWR | O_CLOEXEC);
    if (ctl < 0) { perror("/dev/farpoint-ctl"); send_all(ctrl, "BYE reason=no-driver\n"); return; }
    sess.ctl = ctl;
    farpoint_info info{};
    ioctl(ctl, FARPOINT_IOC_INFO, &info);

    sess.udp = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    int sndbuf = 4 << 20;
    setsockopt(sess.udp, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
    // A known port: the client's microphone packets come back to it (along the video's path, so a
    // stateful firewall sees replies and needs no rule of its own).
    sockaddr_in any{};
    any.sin_family = AF_INET;
    bind(sess.udp, reinterpret_cast<sockaddr*>(&any), sizeof any);
    sockaddr_in bound{};
    socklen_t bl = sizeof bound;
    getsockname(sess.udp, reinterpret_cast<sockaddr*>(&bound), &bl);
    int udp_port = ntohs(bound.sin_port);
    sess.dest.sin_family = AF_INET;
    sess.dest.sin_port = htons(uint16_t(hello.num("udp_port")));
    // The client names its own address: behind the guest's NAT the TCP peer is the gateway.
    std::string udp_addr = hello.get("udp_addr", peer_s);
    inet_pton(AF_INET, udp_addr.c_str(), &sess.dest.sin_addr);

    Input input;
    if (!input.open()) logf("{\"event\":\"warning\",\"what\":\"uinput unavailable; no input\"}");

    // Video and audio encrypted (AES-128-GCM, key from this TLS session) if the client asks: it does
    // unless run with --plain-media (comparisons).
    if (hello.get("media") == "aes128gcm" && !fp::derive_media_key(ctrl, sess.media))
        logf("{\"event\":\"warning\",\"what\":\"media key export failed; media unencrypted\"}");
    send_all(ctrl, "WELCOME version=" + std::to_string(fp::PROTO_VERSION) + " session=" +
                       std::to_string(session_id) + " media=" + (sess.media.on ? "aes128gcm" : "plain") + "\n");
    logf("{\"event\":\"media\",\"encrypted\":%s}", sess.media.on ? "true" : "false");
    // Other monitors connected (a different client's, or changed): this session's go to free outputs
    // first, then replace those one at a time, so the desktop never goes without a monitor.
    std::vector<unsigned> kept_outs, free_outs;
    if (g_linger.active && !reuse)
        for (auto& o : g_linger.outs) kept_outs.push_back(o.output);
    for (unsigned o = 0; o < info.num_outputs; ++o)
        if (std::find(kept_outs.begin(), kept_outs.end(), o) == kept_outs.end() &&
            !(reuse && std::any_of(g_linger.outs.begin(), g_linger.outs.end(), [o](const Linger::Out& lo) { return lo.output == o; })))
            free_outs.push_back(o);
    for (size_t i = 0; i < monitors.size() && i < info.num_outputs; ++i) {
        auto st = std::make_unique<Stream>();
        st->id = int(i);
        st->monitor = int(monitors[i].num("index", long(i)));
        if (reuse && i < g_linger.outs.size()) {   // still connected, as it was: change nothing
            const Linger::Out& lo = g_linger.outs[i];
            st->output = lo.output;
            st->w = lo.w; st->h = lo.h; st->mhz = lo.mhz;
            st->has_ident = lo.has_ident;
            std::memcpy(st->ident, lo.ident, sizeof st->ident);
        } else {
            if (!free_outs.empty()) {
                st->output = free_outs.front();
                free_outs.erase(free_outs.begin());
            } else if (!kept_outs.empty()) {
                st->output = kept_outs.front();
                kept_outs.erase(kept_outs.begin());
                release_output(ctl, st->output);
            } else {
                break;
            }
            const farpoint_output_info& oi = info.outputs[st->output];
            st->w = oi.width; st->h = oi.height; st->mhz = oi.refresh_mhz;
        }
        uint32_t sw = st->w, sh = st->h, smhz = st->mhz;
        if (!(reuse && i < g_linger.outs.size())) {
            configure_output(ctl, cfg, st->output, monitors[i], sw, sh, smhz);
            uint8_t edid_bytes[128];
            if (cfg.identity && parse_edid_hex(monitors[i].get("edid"), edid_bytes)) {
                std::memcpy(st->ident, edid_bytes + 8, sizeof st->ident);
                st->has_ident = true;
            }
            farpoint_connect c{st->output, 1};
            set_connected(ctl, c);
        }
        st->w = sw; st->h = sh; st->mhz = smhz;
        st->cipher.set_key(sess.media, true);
        std::string line = "STREAM id=" + std::to_string(st->id) + " output=" + std::to_string(st->output) +
                           " monitor=" + std::to_string(st->monitor) + " w=" + std::to_string(sw) +
                           " h=" + std::to_string(sh) + " mhz=" + std::to_string(smhz) +
                           " codec=h264";
        send_all(ctrl, line + "\n");
        logf("{\"event\":\"stream\",\"stream\":%d,\"output\":%u,\"monitor\":%d,\"monitor_id\":\"%s\","
             "\"client_conn\":\"%s\",\"client_mode\":\"%sx%s@%s\",\"dest\":\"%s:%lld\"}",
             st->id, st->output, st->monitor, monitors[i].get("id").c_str(), monitors[i].get("conn").c_str(),
             monitors[i].get("w").c_str(), monitors[i].get("h").c_str(), monitors[i].get("mhz").c_str(),
             udp_addr.c_str(), hello.num("udp_port"));
        sess.streams.push_back(std::move(st));
    }
    for (unsigned o : kept_outs) release_output(ctl, o);   // replaced monitors not reused
    // Audio: the virtual "Farpoint" sink in the desktop user's PipeWire, if the client plays audio.
    std::unique_ptr<AudioSender> audio;
    if (g_linger.active) {
        if (resume) audio = std::move(g_linger.audio);
        logf("{\"event\":\"%s\",\"after_s\":%.1f,\"outputs\":%zu,\"audio\":%s}",
             resume ? "resume" : reuse ? "monitors_taken" : "monitors_replaced",
             double(fp::mono_ns() - g_linger.since_ns) / 1e9, g_linger.outs.size(), audio ? "true" : "false");
        g_linger.active = false;
        g_linger.idle = false;
        g_linger.outs.clear();
        g_linger.audio.reset();
    }
    if (hello.get("audio") != "opus") audio.reset();
    if (hello.get("audio") == "opus" && !audio) {
        std::string runtime = fp::seat_user_runtime_dir();
        audio = std::make_unique<AudioSender>();
        int oerr = 0;
        audio->enc = opus_encoder_create(fp::AUDIO_RATE, fp::AUDIO_CHANNELS, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &oerr);
        if (audio->enc) opus_encoder_ctl(audio->enc, OPUS_SET_BITRATE(128000));
        std::string why;
        AudioSender* a = audio.get();
        if (!audio->enc || runtime.empty() ||
            !audio->capture.start(runtime, [a](const float* pcm, uint64_t ts, bool disc) { a->chunk(pcm, ts, disc); }, &why)) {
            logf("{\"event\":\"warning\",\"what\":\"no session audio: %s\"}",
                 runtime.empty() ? "no desktop user on seat0" : !audio->enc ? "Opus encoder" : why.c_str());
            audio.reset();
        }
    }
    if (audio) {
        audio->send_to(sess.dest, sess.media);
        send_all(ctrl, "AUDIO codec=opus rate=" + std::to_string(fp::AUDIO_RATE) + " channels=" +
                           std::to_string(fp::AUDIO_CHANNELS) + " frame=" + std::to_string(fp::AUDIO_FRAME) +
                           " sink_latency_us=" + std::to_string(fp::AudioCapture::kQuantum * 1000000ull / fp::AUDIO_RATE) + "\n");
        logf("{\"event\":\"audio\",\"sink\":\"farpoint\",\"codec\":\"opus\",\"frame_ms\":5,\"kbps\":128,\"resumed\":%s}",
             resume ? "true" : "false");
    }
    // Microphone: a virtual input fed by Farstation's microphone, if the client has one to offer. The
    // client captures only while an application here records from it (MIC on=1).
    std::unique_ptr<fp::MicSource> mic;
    fp::MediaKey mic_key;
    std::function<void()> mic_announce;
    if (hello.get("mic") == "opus" && fp::derive_mic_key(ctrl, mic_key)) {
        std::string runtime = fp::seat_user_runtime_dir(), why;
        mic = std::make_unique<fp::MicSource>();
        Session* sp = &sess;
        // "in use" may be reported the moment the source exists: hold it until MIC port= has gone out.
        auto announced = std::make_shared<std::atomic<bool>>(false), in_use = std::make_shared<std::atomic<bool>>(false);
        mic_announce = [sp, announced, in_use] {
            *announced = true;
            if (*in_use) send_ctrl(*sp, "MIC on=1");
        };
        if (runtime.empty() || !mic->start(runtime, [sp, announced, in_use](bool on) {
                *in_use = on;
                if (*announced) send_ctrl(*sp, std::string("MIC on=") + (on ? "1" : "0"));
                logf("{\"event\":\"mic\",\"in_use\":%s}", on ? "true" : "false");
            }, &why)) {
            logf("{\"event\":\"warning\",\"what\":\"no microphone: %s\"}", runtime.empty() ? "no desktop user on seat0" : why.c_str());
            mic.reset();
        } else {
            send_ctrl(sess, "MIC port=" + std::to_string(udp_port) + " codec=opus rate=" + std::to_string(fp::AUDIO_RATE) +
                                " channels=" + std::to_string(fp::MIC_CHANNELS) + " frame=" + std::to_string(fp::MIC_FRAME));
            mic_announce();
            logf("{\"event\":\"mic\",\"source\":\"farpoint-mic\",\"port\":%d}", udp_port);
        }
    }
    // Webcam: a virtual camera fed by Farstation's camera, if it has one. Farstation runs its camera only
    // while an application here uses the virtual one.
    std::unique_ptr<fp::CamSink> cam;
    if (hello.get("cam") == "mjpeg") {
        cam = std::make_unique<fp::CamSink>();
        Session* sp = &sess;
        std::string why;
        if (!cam->create([sp](bool on) {
                send_ctrl(*sp, on ? "CAM on=1 w=" + std::to_string(fp::CamSink::kW) + " h=" + std::to_string(fp::CamSink::kH) +
                                        " fps=" + std::to_string(fp::CamSink::kFps)
                                  : std::string("CAM on=0"));
                logf("{\"event\":\"camera\",\"in_use\":%s}", on ? "true" : "false");
            }, [](const std::string& j) { logf("%s", j.c_str()); }, &why)) {
            logf("{\"event\":\"warning\",\"what\":\"no virtual camera: %s\"}", why.c_str());
            cam.reset();
        }
    }
    send_all(ctrl, "GO\n");
    // Microphone packets: from the client's address only, decrypted (the mic key) and decoded into the
    // virtual microphone.
    std::thread mic_th;
    if (mic) {
        mic_th = std::thread([&sess, &mic, mic_key] {
            fp::MediaCipher cipher;
            cipher.set_key(mic_key, false);
            int oerr = 0;
            OpusDecoder* dec = opus_decoder_create(fp::AUDIO_RATE, fp::MIC_CHANNELS, &oerr);
            uint8_t pkt[fp::MAX_DATAGRAM];
            float pcm[fp::MIC_FRAME * 6];
            uint32_t next_seq = 0;
            bool have_seq = false;
            uint64_t tick = fp::mono_ns(), bad = 0;
            while (sess.active && !g_stop && dec) {
                pollfd p{sess.udp, POLLIN, 0};
                if (poll(&p, 1, 200) > 0) {
                    sockaddr_in from{};
                    socklen_t fl = sizeof from;
                    ssize_t n = recvfrom(sess.udp, pkt, sizeof pkt, 0, reinterpret_cast<sockaddr*>(&from), &fl);
                    fp::AudioHeader h;
                    if (n >= ssize_t(sizeof h + fp::MEDIA_TAG) && from.sin_addr.s_addr == sess.dest.sin_addr.s_addr) {
                        std::memcpy(&h, pkt, sizeof h);
                        uint8_t tail[8];
                        fp::mic_nonce_tail(h.seq, tail);
                        size_t len = size_t(n) - sizeof h - fp::MEDIA_TAG;
                        if (h.magic != fp::MIC_MAGIC || !(h.flags & fp::AF_ENCRYPTED) ||
                            !cipher.open(tail, pkt, sizeof h, pkt + sizeof h, len)) {
                            bad++;
                        } else {
                            int32_t delta = have_seq ? int32_t(h.seq - next_seq) : 0;
                            // Each capture on Farstation numbers its packets from 0 again: a jump back is a new
                            // capture (fresh decoder state), not a late duplicate. (Only a packet or two behind is.)
                            if (have_seq && delta < -8) {
                                opus_decoder_ctl(dec, OPUS_RESET_STATE);
                                have_seq = false;
                                delta = 0;
                            }
                            if (delta >= 0) {
                                for (int32_t i = 0; i < delta && i < 3; ++i) {   // lost: Opus concealment
                                    int got = opus_decode_float(dec, nullptr, 0, pcm, fp::MIC_FRAME, 0);
                                    if (got > 0) mic->push(pcm, size_t(got));
                                }
                                int got = opus_decode_float(dec, pkt + sizeof h, int(len), pcm, fp::MIC_FRAME * 6, 0);
                                if (got > 0) mic->push(pcm, size_t(got));
                                next_seq = h.seq + 1;
                                have_seq = true;
                            }
                        }
                    }
                }
                uint64_t now = fp::mono_ns();
                if (now - tick >= 1000000000ull) {
                    tick = now;
                    std::string st = mic->stats();
                    if (st.rfind("active=1", 0) == 0 || bad) {
                        std::string js = "{\"kind\":\"host_mic\",\"rejected\":" + std::to_string(bad);
                        std::istringstream is(st);
                        for (std::string kv; is >> kv;) {
                            size_t eq = kv.find('=');
                            js += ",\"" + kv.substr(0, eq) + "\":" + kv.substr(eq + 1);
                        }
                        logf("%s}", js.c_str());
                    }
                    bad = 0;
                }
            }
            if (dec) opus_decoder_destroy(dec);
        });
    }
    g_host_state = "busy";

    for (auto& st : sess.streams) {
        if (sess.gpu) st->conv_th = std::thread(gpu_convert_thread, std::ref(sess), std::ref(*st));
        st->th = sess.gpu ? std::thread(gpu_encoder_thread, std::ref(sess), std::ref(*st))
                          : std::thread(encoder_thread, std::ref(sess), std::ref(*st));
    }
    std::thread ft(frame_thread, std::ref(sess), ctl);

    // --- control loop ---
    std::string line;
    while (rd.next(line)) handle_msg(sess, input, fp::parse_msg(line));
    uint64_t last_twin_check = 0, last_rx = fp::mono_ns(), last_power_check = 0;
    // Each virtual monitor's power (the desktop switches it off when idle): sent to the client, which puts
    // the real monitor in standby rather than leaving the last (dimmed) frame on it. -1: not sent yet.
    std::vector<int> power(sess.streams.size(), -1);
    // Lost: the connection dropped without a goodbye, went silent (the client pings every 500 ms), or the
    // same client connected again. The virtual monitors then linger for a reconnect.
    bool lost = false, twin_returned = false;
    std::string lost_why;
    // Farstation's USB devices (remote USB), each on a connection of its own, for this session.
    fp::UsbHost usb([](const std::string& j) { logf("%s", j.c_str()); });
    while (sess.active && !g_stop) {
        // Safety net: a virtual monitor's physical twin back on this machine (the client normally ends the
        // session first, when its monitors disappear). Both at once would make the desktop mix up their
        // saved layouts: remove the virtual one at once and end the session. Kernel hotplug events catch a
        // monitor the moment it attaches, the 500 ms poll anything else.
        uint64_t now_ns = fp::mono_ns();
        bool drm_event = drain_uevents(uevents);
        if (cfg.hotplug_session && (drm_event || now_ns - last_twin_check >= 500000000ull)) {
            last_twin_check = now_ns;
            std::string twin;
            for (auto& st : sess.streams) {
                if (!st->has_ident || (twin = physical_twin(st->ident)).empty()) continue;
                farpoint_connect c{st->output, 0};
                set_connected(ctl, c);
                logf("{\"event\":\"physical_monitor_returned\",\"output\":%u,\"connector\":\"%s\",\"action\":\"end session\"}",
                     st->output, twin.c_str());
                break;
            }
            if (!twin.empty()) { twin_returned = true; send_all(ctrl, "BYE reason=physical_monitor_returned\n"); break; }
        }
        if (now_ns - last_rx > 3000000000ull) { lost = true; lost_why = "client silent for 3 s"; break; }
        if (now_ns - last_power_check >= 250000000ull) {
            last_power_check = now_ns;
            farpoint_info pi{};
            if (ioctl(ctl, FARPOINT_IOC_INFO, &pi) == 0)
                for (size_t i = 0; i < sess.streams.size(); ++i) {
                    Stream& st = *sess.streams[i];
                    int on = st.output < pi.num_outputs && pi.outputs[st.output].active ? 1 : 0;
                    if (on == power[i]) continue;
                    power[i] = on;
                    send_ctrl(sess, "POWER stream=" + std::to_string(st.id) + " on=" + std::to_string(on));
                    logf("{\"event\":\"output_power\",\"stream\":%d,\"output\":%u,\"on\":%s}", st.id, st.output,
                         on ? "true" : "false");
                    if (on) { st.want_key = true; st.cv.notify_one(); }   // a fresh picture as it wakes
                }
        }
        pollfd pf[5] = {{ctrl.fd, POLLIN, 0}, {ls, POLLIN, 0}, {g_disc, POLLIN, 0}, {input.keyboard_fd(), POLLIN, 0},
                        {uevents, POLLIN, 0}};
        int r = poll(pf, uevents >= 0 ? 5 : 4, 200);
        if (r > 0 && (pf[2].revents & POLLIN)) answer_discovery(g_disc, *g_id, g_port);
        if (r > 0 && (pf[3].revents & POLLIN))   // the desktop changed a lock LED: light Farstation's keyboards
            for (auto [code, value] : input.read_leds())
                send_ctrl(sess, "LED code=" + std::to_string(code) + " value=" + std::to_string(value));
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pf[1].revents & POLLIN) {   // a new connection while this session runs
            sockaddr_in np{};
            socklen_t pl = sizeof np;
            int c = accept4(ls, reinterpret_cast<sockaddr*>(&np), &pl, SOCK_CLOEXEC);
            if (c >= 0) {
                char np_s[64];
                inet_ntop(AF_INET, &np.sin_addr, np_s, sizeof np_s);
                if (np.sin_addr.s_addr != peer.sin_addr.s_addr) {
                    logf("{\"event\":\"busy\",\"peer\":\"%s\"}", np_s);
                    close(c);   // (no TLS handshake here: the client retries)
                } else {
                    // Our client: a USB device, a command, or the session itself again (it lost this connection).
                    int one = 1;
                    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                    auto conn = std::make_unique<fp::TlsConn>();
                    std::string why, first;
                    if (conn->handshake(g_tls, c, true, 2000, &why) && conn->peer_fingerprint == ctrl.peer_fingerprint &&
                        conn->read_line(first, 3000)) {
                        fp::Msg fm = fp::parse_msg(first);
                        if (fm.type == "USB") {
                            usb.add(std::move(conn), fm);
                        } else if (fm.type == "CAM") {
                            if (cam) cam->add_stream(std::move(conn));
                        } else if (fm.type == "COMMAND") {
                            handle_command(*conn, fm, np_s);
                        } else {
                            next.conn = std::move(conn);
                            next.peer = np;
                            next.first = first;
                            lost = true;
                            lost_why = "client reconnected";
                            break;
                        }
                    }
                }
            }
        }
        // Read everything TLS has (records may hold more than one poll wake-up's worth).
        ssize_t n;
        bool closed = false;
        while ((n = ctrl.read(buf, sizeof buf)) > 0) {
            last_rx = fp::mono_ns();
            rd.feed(buf, size_t(n));
            while (rd.next(line)) handle_msg(sess, input, fp::parse_msg(line));
        }
        if (n == 0 || n == -1) closed = true;
        if (closed && sess.active) {
            lost = true;
            lost_why = n == 0 ? "connection closed" : "connection error";
            break;
        }
    }
    usb.stop_all();   // Farstation's devices detached (it attaches them again after a reconnect)
    cam.reset();      // the virtual camera removed
    g_host_state = "idle";
    if (g_stop) send_all(ctrl, "BYE reason=host_stopping\n");   // the client reconnects when the host is back
    bool linger = lost && !g_stop && cfg.hotplug_session && cfg.linger_s > 0;
    // Otherwise idle (also while the host restarts: its next run takes them), unless a real monitor is
    // connected now.
    std::string physical = cfg.hotplug_session && cfg.keep_monitors && !twin_returned ? physical_monitor() : "";
    bool keep = !linger && cfg.hotplug_session && cfg.keep_monitors && !twin_returned && physical.empty();
    bool arm = !linger && !keep && cfg.hotplug_session && cfg.keep_monitors;   // a real monitor is back
    if (lost) logf("{\"event\":\"connection_lost\",\"why\":\"%s\",\"linger_s\":%d}", lost_why.c_str(),
                   linger ? cfg.linger_s : 0);
    sess.active = false;
    input.release_all("session_end");
    // Disconnected, so the desktop doesn't see them: back to the farpoint identity for the next client.
    if (cfg.hotplug_session && !linger && !keep)
        for (auto& st : sess.streams) {
            farpoint_connect c{st->output, 0};
            if (arm) set_connected(ctl, c);
            else release_output(ctl, st->output);
        }
    if (mic_th.joinable()) mic_th.join();
    mic.reset();    // removes the virtual microphone
    ft.join();      // no more frames are handed to the convert threads
    for (auto& st : sess.streams) {
        st->raw_cv.notify_all();
        if (st->conv_th.joinable()) st->conv_th.join();
        st->cv.notify_all();
        st->th.join();
    }
    std::vector<Linger::Out> outs;
    for (auto& st : sess.streams) {
        Linger::Out o;
        o.output = st->output;
        o.w = st->w; o.h = st->h; o.mhz = st->mhz;
        o.has_ident = st->has_ident;
        std::memcpy(o.ident, st->ident, sizeof o.ident);
        outs.push_back(o);
    }
    if (arm) {
        g_armed.active = true;
        g_armed.key = key;
        g_armed.outs = outs;
        logf("{\"event\":\"monitors_armed\",\"why\":\"session end\",\"detail\":\"%s\",\"outputs\":%zu}",
             twin_returned ? "physical_monitor_returned" : physical.c_str(), outs.size());
    }
    if (linger || keep) {
        g_linger.active = true;
        g_linger.idle = keep;
        g_linger.peer = peer.sin_addr;
        g_linger.key = key;
        g_linger.outs = outs;
        if (linger) {
            if (audio) audio->pause();
            g_linger.audio = std::move(audio);
        }
        g_linger.since_ns = fp::mono_ns();
        g_linger.deadline_ns = g_linger.since_ns + uint64_t(cfg.linger_s) * 1000000000ull;
    }
    audio.reset();  // removes the virtual sink; the desktop's default output returns
    close(ctl);     // the driver releases anything still held (connected outputs stay connected)
    close(sess.udp);
    logf("{\"event\":\"session_end\",\"session\":\"%llx\",\"lingering\":%s,\"monitors_kept\":%s%s%s}",
         (unsigned long long)session_id, linger ? "true" : "false", linger || keep ? "true" : "false",
         physical.empty() ? "" : ",\"real_monitor\":\"", physical.empty() ? "" : (physical + "\"").c_str());
}

}  // namespace

int main(int argc, char** argv) {
    int port = fp::CONTROL_PORT;
    HostConfig cfg;
    std::string listen_addr = "0.0.0.0";
    std::string action, action_arg;   // management commands (run as root, e.g. sudo farpoint-host --pair-code)
    std::string log_dir;
    int log_days = fp::HostLog::kDefaultDays;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--port" && i + 1 < argc) port = std::atoi(argv[++i]);
        else if (a == "--bitrate" && i + 1 < argc) cfg.bitrate = std::atoi(argv[++i]);
        else if (a == "--x264-preset" && i + 1 < argc) cfg.preset = argv[++i];
        else if (a == "--threads" && i + 1 < argc) cfg.threads = std::atoi(argv[++i]);
        else if (a == "--encoder" && i + 1 < argc) cfg.encoder = argv[++i];
        else if (a == "--render" && i + 1 < argc) cfg.render = argv[++i];
        else if (a == "--hotplug-session") cfg.hotplug_session = true;
        else if (a == "--trace" && i + 1 < argc) cfg.trace = argv[++i];
        else if (a == "--no-identity") cfg.identity = false;
        else if (a == "--1080p") cfg.native = false;
        else if (a == "--listen" && i + 1 < argc) listen_addr = argv[++i];
        else if (a == "--linger" && i + 1 < argc) cfg.linger_s = std::atoi(argv[++i]);
        else if (a == "--no-keep-monitors") cfg.keep_monitors = false;
        else if (a == "--console-port" && i + 1 < argc) cfg.console_port = argv[++i];
        else if (a == "--release-console") action = a;
        else if (a == "--restore-monitors" || a == "--release-monitors") action = a;
        else if (a == "--state" && i + 1 < argc) cfg.state_dir = argv[++i];
        else if (a == "--log-dir" && i + 1 < argc) log_dir = argv[++i];
        else if (a == "--log-days" && i + 1 < argc) log_days = std::atoi(argv[++i]);
        else if (a == "--pair-code" || a == "--new-pair-code" || a == "--clients") action = a;
        else if (a == "--unpair" && i + 1 < argc) { action = a; action_arg = argv[++i]; }
        else {
            std::fprintf(stderr, "usage: %s [--port N] [--listen ADDR] [--bitrate MBPS] [--encoder auto|vaapi|x264] "
                                 "[--render PATH] [--hotplug-session] [--linger S] [--no-keep-monitors] [--console-port NAME] [--no-identity] [--1080p] [--trace PATH] "
                                 "[--x264-preset P] [--threads N] [--state DIR] [--log-dir DIR] [--log-days N]\n"
                                 "       %s --pair-code | --new-pair-code | --clients | --unpair NAME|KEY   [--state DIR]\n"
                                 "       %s --restore-monitors | --release-monitors   the kept virtual monitors (boot; uninstall)\n"
                                 "       %s --release-console --console-port NAME   the console port back to normal (service stop)\n",
                         argv[0], argv[0], argv[0], argv[0]);
            return 2;
        }
    }
    g_console_port = cfg.console_port;
    if (action == "--release-console") {   // ExecStopPost: whatever way the host ended
        std::string path = console_status_path();
        return path.empty() || write_console_status(path, "detect") ? 0 : 1;
    }
    if (action == "--release-monitors") { release_all_outputs(); return 0; }
    if (action == "--restore-monitors") {   // at boot, before the login screen: the last layout
        if (std::string real = physical_monitor(); !real.empty())
            logf("{\"event\":\"monitors_not_kept\",\"why\":\"real monitor\",\"connector\":\"%s\"}", real.c_str());
        else if (!keep_saved_layout(cfg, "boot"))
            logf("{\"event\":\"monitors_not_kept\",\"why\":\"no saved layout or no driver\"}");
        return 0;
    }
    mkdir(cfg.state_dir.c_str(), 0700);
    fp::Identity id;
    std::string why;
    if (!fp::load_or_create_identity(cfg.state_dir, "host", host_name(), 0600, id, &why)) {
        std::fprintf(stderr, "farpoint-host: identity in %s: %s\n", cfg.state_dir.c_str(), why.c_str());
        return 1;
    }
    if (action == "--pair-code" || action == "--new-pair-code") {
        std::string code = pairing_code(cfg.state_dir, action == "--new-pair-code");
        if (code.empty()) { std::fprintf(stderr, "cannot write %s/pairing-code\n", cfg.state_dir.c_str()); return 1; }
        std::printf("Pairing code for %s:  %s\n(host key %s)\n", host_name().c_str(), fp::format_code(code).c_str(),
                    fp::short_fingerprint(id.fingerprint).c_str());
        if (action == "--new-pair-code") std::printf("Clients already paired stay paired.\n");
        return 0;
    }
    if (action == "--clients" || action == "--unpair") {
        std::vector<PairedClient> clients = load_clients(cfg.state_dir), keep;
        for (auto& c : clients) {
            bool drop = action == "--unpair" && (c.name == action_arg || c.fpr.rfind(action_arg, 0) == 0 ||
                                                  fp::short_fingerprint(c.fpr) == action_arg);
            if (action == "--clients") std::printf("%-24s %s\n", c.name.c_str(), fp::short_fingerprint(c.fpr).c_str());
            else if (drop) std::printf("unpaired %s (%s)\n", c.name.c_str(), fp::short_fingerprint(c.fpr).c_str());
            if (!drop) keep.push_back(c);
        }
        if (action == "--clients" && clients.empty()) std::printf("no paired clients\n");
        if (action == "--unpair") {
            if (keep.size() == clients.size()) { std::fprintf(stderr, "no client %s\n", action_arg.c_str()); return 1; }
            if (!save_clients(cfg.state_dir, keep)) return 1;
        }
        return 0;
    }
    if (!log_dir.empty()) {
        if (fp::host_log().open(log_dir, log_days, &why)) std::atexit([] { fp::host_log().close(); });
        else std::fprintf(stderr, "farpoint-host: log files: %s (logging to stdout only)\n", why.c_str());
    }
    if (pairing_code(cfg.state_dir).empty()) std::fprintf(stderr, "farpoint-host: cannot create the pairing code\n");
    SSL_CTX* tls = fp::make_tls_ctx(true, id, &why);
    if (!tls) { std::fprintf(stderr, "farpoint-host: TLS: %s\n", why.c_str()); return 1; }
    struct sigaction sa{};
    sa.sa_handler = [](int) { g_stop = true; };
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);

    int ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(uint16_t(port));
    inet_pton(AF_INET, listen_addr.c_str(), &a.sin_addr);
    if (bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof a) || listen(ls, 1)) { perror("listen"); return 1; }
    g_disc = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    setsockopt(g_disc, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(g_disc, reinterpret_cast<sockaddr*>(&a), sizeof a)) { perror("discovery socket"); close(g_disc); g_disc = -1; }
    g_id = &id;
    g_port = port;
    logf("{\"event\":\"listening\",\"addr\":\"%s:%d\",\"version\":%d,\"host_key\":\"%s\",\"paired_clients\":%zu}",
         listen_addr.c_str(), port, fp::PROTO_VERSION, fp::short_fingerprint(id.fingerprint).c_str(),
         load_clients(cfg.state_dir).size());
    // Kernel hotplug events (DRM connector changes), for the physical-twin checks.
    int uevents = -1;
    if (cfg.hotplug_session) {
        uevents = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
        sockaddr_nl nl{};
        nl.nl_family = AF_NETLINK;
        nl.nl_groups = 1;   // kernel uevents
        if (uevents >= 0 && bind(uevents, reinterpret_cast<sockaddr*>(&nl), sizeof nl) < 0) { close(uevents); uevents = -1; }
    }
    g_tls = tls;
    g_console.start();
    fp::UsbHost::load_driver();
    if (cfg.hotplug_session && cfg.keep_monitors) {   // monitors kept by the boot step or the previous run
        if (std::string real = physical_monitor(); !real.empty()) keep_saved_layout(cfg, "host start", false);
        else keep_saved_layout(cfg, "host start");
    }
    Incoming next;
    uint64_t last_twin_check = 0;
    while (!g_stop) {
        if (next.conn) {   // the same client again, received during its session: a new session at once
            Incoming in = std::move(next);
            next = Incoming{};
            char peer_s[64];
            inet_ntop(AF_INET, &in.peer.sin_addr, peer_s, sizeof peer_s);
            fp::Msg fm = fp::parse_msg(in.first);
            if (fm.type == "PAIR") { handle_pair(*in.conn, fm, peer_s, in.peer.sin_addr, cfg, id); continue; }
            run_session(*in.conn, in.peer, cfg, ls, uevents, next, in.first + "\n" + in.conn->take_buffered());
            continue;
        }
        sockaddr_in peer{};
        int c = -1;
        {
            bool drm_event = drain_uevents(uevents);
            uint64_t now = fp::mono_ns();
            bool check = drm_event || now - last_twin_check >= 500000000ull;
            bool keeping = cfg.hotplug_session && cfg.keep_monitors;
            if (check) last_twin_check = now;
            if (g_linger.active && !g_linger.idle && now >= g_linger.deadline_ns) {   // a lost session's: no reconnect
                if (!keeping) {
                    end_linger("no reconnect in time");
                } else if (std::string real = physical_monitor(); !real.empty()) {
                    arm_kept("no reconnect in time", real);
                } else {
                    g_linger.audio.reset();
                    g_linger.idle = true;
                    logf("{\"event\":\"monitors_kept\",\"why\":\"no reconnect in time\",\"outputs\":%zu}", g_linger.outs.size());
                }
            } else if (g_linger.active && check) {   // a real monitor back: the virtual ones go
                std::string real;
                if (keeping) real = physical_monitor();
                else
                    for (auto& o : g_linger.outs)
                        if (o.has_ident && !(real = physical_twin(o.ident)).empty()) break;
                if (!real.empty()) {
                    if (keeping) arm_kept("physical_monitor_returned", real);
                    else end_linger("physical_monitor_returned", real);
                }
            } else if (!g_linger.active && keeping && check && physical_monitor().empty()) {
                // the desktop never goes without a monitor: armed ones at once, else the saved layout
                if (!connect_armed(now)) keep_saved_layout(cfg, "no monitors");
            }
            pollfd p[3] = {{ls, POLLIN, 0}, {g_disc, POLLIN, 0}, {uevents, POLLIN, 0}};
            if (poll(p, uevents >= 0 ? 3 : 2, g_linger.active ? 200 : 500) <= 0) continue;
            if (p[1].revents & POLLIN) answer_discovery(g_disc, id, port);
            if (!(p[0].revents & POLLIN)) continue;
            socklen_t pl = sizeof peer;
            c = accept4(ls, reinterpret_cast<sockaddr*>(&peer), &pl, SOCK_CLOEXEC);
            if (c < 0) continue;
        }
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        char peer_s[64];
        inet_ntop(AF_INET, &peer.sin_addr, peer_s, sizeof peer_s);
        fp::TlsConn conn;
        if (!conn.handshake(tls, c, true, 5000, &why)) {
            logf("{\"event\":\"refused\",\"peer\":\"%s\",\"why\":\"%s\"}", peer_s, why.c_str());
            continue;
        }
        // Paired clients get a session; anyone else may only pair.
        if (!find_client(load_clients(cfg.state_dir), conn.peer_fingerprint)) {
            serve_unpaired(conn, peer_s, peer.sin_addr, cfg, id);
            continue;
        }
        // A command (power control from the machine chooser) or a session: the first line says which.
        std::string first;
        if (!conn.read_line(first, 10000)) continue;
        fp::Msg fm = fp::parse_msg(first);
        if (fm.type == "COMMAND") { handle_command(conn, fm, peer_s); continue; }
        if (fm.type == "PAIR") { handle_pair(conn, fm, peer_s, peer.sin_addr, cfg, id); continue; }
        if (fm.type == "USB") { conn.write_all("USB_FAIL what=no_session\n"); continue; }
        run_session(conn, peer, cfg, ls, uevents, next, first + "\n" + conn.take_buffered());   // one client at a time
    }
    if (g_linger.active && cfg.hotplug_session && cfg.keep_monitors && physical_monitor().empty())
        logf("{\"event\":\"monitors_kept\",\"why\":\"host stopping (its next run takes them)\",\"outputs\":%zu}", g_linger.outs.size());
    else
        end_linger("host stopping");
    g_console.finish();
    if (uevents >= 0) close(uevents);
    close(ls);
    return 0;
}
