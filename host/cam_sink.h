// Host webcam: a v4l2loopback virtual camera fed by Farstation's camera (common/farpoint_cam.h).
#pragma once

#include "../common/farpoint_cam.h"
#include "../common/farpoint_tls.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

#include <dirent.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fp {

// v4l2loopback's control device (v4l2loopback.h, v0.15.4).
struct v4l2_loopback_config {
    int32_t output_nr;
    int32_t unused;            // capture_nr: the same device
    char card_label[32];
    uint32_t min_width, max_width, min_height, max_height;
    int32_t max_buffers, max_openers, debug;
    int32_t announce_all_caps; // 0: exclusive caps (a capture device once fed: what browsers want)
};
#define FP_V4L2LOOPBACK_CTL_ADD _IOW('~', 1, struct v4l2_loopback_config)
#define FP_V4L2LOOPBACK_CTL_REMOVE _IOW('~', 2, __u32)

class CamSink {
public:
    using OnUse = std::function<void(bool on)>;   // an application started / stopped using the camera
    using Log = std::function<void(const std::string& json)>;
    static constexpr unsigned kW = 1280, kH = 720, kFps = 30;

    ~CamSink() { destroy(); }

    bool create(OnUse on_use, Log log, std::string* why) {
        on_use_ = std::move(on_use);
        log_ = std::move(log);
        if (access("/dev/v4l2loopback", F_OK) != 0 &&
            std::system("/usr/bin/modprobe v4l2loopback devices=0 >/dev/null 2>&1") != 0) {}   // the open below reports it
        int ctl = open("/dev/v4l2loopback", O_RDWR | O_CLOEXEC);
        if (ctl < 0) { *why = "no v4l2loopback control device"; return false; }
        v4l2_loopback_config c{};
        c.output_nr = -1;
        c.unused = -1;
        std::snprintf(c.card_label, sizeof c.card_label, "Farpoint camera (Farstation)");
        c.min_width = 160; c.max_width = 1920; c.min_height = 120; c.max_height = 1080;
        c.max_buffers = 2;
        c.max_openers = 10;
        c.announce_all_caps = 0;
        nr_ = ioctl(ctl, FP_V4L2LOOPBACK_CTL_ADD, &c);
        close(ctl);
        if (nr_ < 0) { *why = std::string("v4l2loopback add: ") + std::strerror(errno); return false; }
        path_ = "/dev/video" + std::to_string(nr_);
        for (int i = 0; i < 20 && (fd_ = open(path_.c_str(), O_RDWR | O_CLOEXEC)) < 0; ++i) usleep(50000);   // udev
        if (fd_ < 0) { *why = "open " + path_; destroy(); return false; }
        v4l2_format f{};
        f.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        f.fmt.pix.width = kW;
        f.fmt.pix.height = kH;
        f.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
        f.fmt.pix.field = V4L2_FIELD_NONE;
        f.fmt.pix.bytesperline = kW * 2;
        f.fmt.pix.sizeimage = kW * kH * 2;
        f.fmt.pix.colorspace = V4L2_COLORSPACE_SRGB;
        if (ioctl(fd_, VIDIOC_S_FMT, &f) != 0) { *why = std::string("format: ") + std::strerror(errno); destroy(); return false; }
        v4l2_streamparm parm{};
        parm.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        parm.parm.output.timeperframe = {1, kFps};
        ioctl(fd_, VIDIOC_S_PARM, &parm);
        placeholder_.assign(size_t(kW) * kH * 2, 0);
        for (size_t i = 0; i < placeholder_.size(); i += 4) {   // dark grey, YUYV
            placeholder_[i] = 40; placeholder_[i + 1] = 128; placeholder_[i + 2] = 40; placeholder_[i + 3] = 128;
        }
        stop_ = false;
        writer_ = std::thread([this] { write_loop(); });
        log_("{\"event\":\"camera\",\"virtual\":\"" + path_ + "\",\"size\":\"" + std::to_string(kW) + "x" + std::to_string(kH) + "\"}");
        return true;
    }

    // A camera connection from Farstation (its CAM line read): decode its frames into the virtual camera.
    void add_stream(std::unique_ptr<TlsConn> conn) {
        end_stream();
        stream_stop_ = false;
        stream_ = std::thread([this, c = std::shared_ptr<TlsConn>(std::move(conn))] { read_loop(*c); c->close(); });
    }

    void destroy() {
        end_stream();
        stop_ = true;
        cv_.notify_all();
        if (writer_.joinable()) writer_.join();
        if (fd_ >= 0) { close(fd_); fd_ = -1; }
        if (nr_ >= 0) {
            int ctl = open("/dev/v4l2loopback", O_RDWR | O_CLOEXEC);
            __u32 nr = __u32(nr_);
            bool ok = ctl >= 0 && ioctl(ctl, FP_V4L2LOOPBACK_CTL_REMOVE, &nr) == 0;
            if (ctl >= 0) close(ctl);
            if (log_) log_(std::string("{\"event\":\"camera\",\"removed\":") + (ok ? "true" : "false") + ",\"virtual\":\"" + path_ + "\"}");
            nr_ = -1;
        }
    }

private:
    void end_stream() {
        stream_stop_ = true;
        if (stream_.joinable()) stream_.join();
    }

    // How many other processes have the virtual camera open (/proc/*/fd).
    int readers() const {
        int n = 0;
        DIR* d = opendir("/proc");
        if (!d) return 0;
        std::string self = std::to_string(getpid());
        while (dirent* e = readdir(d)) {
            if (!std::isdigit(static_cast<unsigned char>(e->d_name[0])) || self == e->d_name) continue;
            std::string fds = std::string("/proc/") + e->d_name + "/fd";
            DIR* f = opendir(fds.c_str());
            if (!f) continue;
            bool has = false;
            while (dirent* x = readdir(f)) {
                char target[64];
                ssize_t l = readlink((fds + "/" + x->d_name).c_str(), target, sizeof target - 1);
                if (l > 0) { target[l] = 0; if (path_ == target) { has = true; break; } }
            }
            closedir(f);
            n += has;
        }
        closedir(d);
        return n;
    }

    // Feeds the device: the newest decoded frame as it arrives, else the placeholder 5 times a second.
    // Tells the client to start (an application has had it open for 1 s: not a browser listing devices)
    // and to stop (none for 2 s).
    void write_loop() {
        uint64_t last_check = 0, open_since = 0, closed_since = 0;
        bool on = false;
        while (!stop_) {
            std::vector<uint8_t> frame;
            {
                std::unique_lock<std::mutex> l(m_);
                cv_.wait_for(l, std::chrono::milliseconds(200), [this] { return have_frame_ || stop_; });
                if (have_frame_) { frame.swap(latest_); have_frame_ = false; }
            }
            const std::vector<uint8_t>& out = frame.empty() ? placeholder_ : frame;
            if (frame.empty() && mono_ns() - last_frame_ns_ < 500000000ull) {
                // streaming: no placeholder between frames
            } else if (write(fd_, out.data(), out.size()) < 0) {
                // no reader is fine (v4l2loopback keeps the newest)
            }
            uint64_t now = mono_ns();
            if (now - last_check >= 500000000ull) {
                last_check = now;
                int r = readers();
                if (r > 0) { closed_since = 0; if (!open_since) open_since = now; }
                else { open_since = 0; if (!closed_since) closed_since = now; }
                if (!on && open_since && now - open_since >= 1000000000ull) { on = true; on_use_(true); }
                if (on && closed_since && now - closed_since >= 2000000000ull) { on = false; on_use_(false); }
            }
        }
        if (on) on_use_(false);
    }

    static bool read_exact(TlsConn& c, std::string& pending, uint8_t* dst, size_t n, const std::atomic<bool>& stop) {
        size_t got = 0;
        if (!pending.empty()) {
            size_t k = std::min(n, pending.size());
            std::memcpy(dst, pending.data(), k);
            pending.erase(0, k);
            got = k;
        }
        while (got < n && !stop) {
            ssize_t r = c.read(dst + got, n - got);
            if (r > 0) { got += size_t(r); continue; }
            if (r == 0 || r == -1) return false;
            pollfd p{c.fd, POLLIN, 0};
            poll(&p, 1, 200);
        }
        return got == n;
    }

    void read_loop(TlsConn& c) {
        const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
        AVCodecContext* ctx = codec ? avcodec_alloc_context3(codec) : nullptr;
        if (!ctx || avcodec_open2(ctx, codec, nullptr) < 0) { log_("{\"event\":\"error\",\"what\":\"MJPEG decoder\"}"); return; }
        AVPacket* pkt = av_packet_alloc();
        AVFrame* fr = av_frame_alloc();
        SwsContext* sws = nullptr;
        std::string pending = c.take_buffered();
        std::vector<uint8_t> jpeg;
        uint64_t frames = 0, bad = 0, tick = mono_ns();
        log_("{\"event\":\"camera\",\"streaming\":true}");
        while (!stream_stop_ && !stop_) {
            CamFrame h;
            if (!read_exact(c, pending, reinterpret_cast<uint8_t*>(&h), sizeof h, stream_stop_)) break;
            if (h.magic != CAM_MAGIC || h.bytes == 0 || h.bytes > CAM_MAX_FRAME) break;
            jpeg.resize(h.bytes + AV_INPUT_BUFFER_PADDING_SIZE);
            if (!read_exact(c, pending, jpeg.data(), h.bytes, stream_stop_)) break;
            std::memset(jpeg.data() + h.bytes, 0, AV_INPUT_BUFFER_PADDING_SIZE);
            pkt->data = jpeg.data();
            pkt->size = int(h.bytes);
            if (avcodec_send_packet(ctx, pkt) < 0 || avcodec_receive_frame(ctx, fr) < 0) { bad++; continue; }
            sws = sws_getCachedContext(sws, fr->width, fr->height, AVPixelFormat(fr->format), int(kW), int(kH), AV_PIX_FMT_YUYV422,
                                       SWS_BILINEAR, nullptr, nullptr, nullptr);
            std::vector<uint8_t> out(size_t(kW) * kH * 2);
            uint8_t* dst[1] = {out.data()};
            int stride[1] = {int(kW * 2)};
            sws_scale(sws, fr->data, fr->linesize, 0, fr->height, dst, stride);
            av_frame_unref(fr);
            {
                std::lock_guard<std::mutex> l(m_);
                latest_.swap(out);
                have_frame_ = true;
                last_frame_ns_ = mono_ns();
            }
            cv_.notify_one();
            frames++;
            uint64_t now = mono_ns();
            if (now - tick >= 1000000000ull) {
                log_("{\"kind\":\"host_camera\",\"fps\":" + std::to_string(frames) + ",\"bad\":" + std::to_string(bad) + "}");
                frames = bad = 0;
                tick = now;
            }
        }
        log_("{\"event\":\"camera\",\"streaming\":false}");
        sws_freeContext(sws);
        av_frame_free(&fr);
        av_packet_free(&pkt);
        avcodec_free_context(&ctx);
    }

    OnUse on_use_;
    Log log_;
    int nr_ = -1, fd_ = -1;
    std::string path_;
    std::vector<uint8_t> placeholder_;
    std::mutex m_;
    std::condition_variable cv_;
    std::vector<uint8_t> latest_;
    bool have_frame_ = false;
    std::atomic<uint64_t> last_frame_ns_{0};
    std::atomic<bool> stop_{true}, stream_stop_{true};
    std::thread writer_, stream_;
};

}  // namespace fp
