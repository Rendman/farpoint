// Client webcam: Farstation's camera (V4L2, MJPEG) streamed to the workstation's virtual camera while an
// application there uses it (common/farpoint_cam.h).
#pragma once

#include "../common/farpoint_cam.h"
#include "../common/farpoint_tls.h"

#include <dirent.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace fp {

// The first V4L2 capture device offering MJPEG ("" if none).
inline std::string find_mjpeg_camera() {
    DIR* d = opendir("/dev");
    if (!d) return "";
    std::vector<std::string> devs;
    while (dirent* e = readdir(d))
        if (std::strncmp(e->d_name, "video", 5) == 0) devs.push_back(std::string("/dev/") + e->d_name);
    closedir(d);
    std::sort(devs.begin(), devs.end());
    for (const std::string& p : devs) {
        int fd = open(p.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        v4l2_capability cap{};
        bool ok = ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0 && (cap.device_caps & V4L2_CAP_VIDEO_CAPTURE) &&
                  (cap.device_caps & V4L2_CAP_STREAMING) && std::strstr(reinterpret_cast<char*>(cap.driver), "v4l2 loopback") == nullptr;
        bool mjpeg = false;
        for (unsigned i = 0; ok && !mjpeg; ++i) {
            v4l2_fmtdesc f{};
            f.index = i;
            f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            if (ioctl(fd, VIDIOC_ENUM_FMT, &f) != 0) break;
            mjpeg = f.pixelformat == V4L2_PIX_FMT_MJPEG;
        }
        close(fd);
        if (ok && mjpeg) return p;
    }
    return "";
}

class CamIn {
public:
    using Connect = std::function<std::unique_ptr<TlsConn>(std::string* why)>;
    using Log = std::function<void(const std::string& json)>;

    ~CamIn() { stop(); }

    void start(const std::string& device, unsigned w, unsigned h, unsigned fps, Connect connect, Log log) {
        stop();
        stop_ = false;
        th_ = std::thread([=, this] { run(device, w, h, fps, connect, log); });
    }

    void stop() {
        stop_ = true;
        if (th_.joinable()) th_.join();
    }

    bool running() const { return th_.joinable() && !done_; }

private:
    void run(const std::string& device, unsigned w, unsigned h, unsigned fps, const Connect& connect, const Log& log) {
        done_ = false;
        std::string why = capture(device, w, h, fps, connect, log);
        log("{\"event\":\"camera\",\"capturing\":false" + (why.empty() ? std::string() : ",\"what\":\"" + why + "\"") + "}");
        done_ = true;
    }

    // Opens the camera, streams frames until stop or the connection ends. "" or why it stopped early.
    std::string capture(const std::string& device, unsigned w, unsigned h, unsigned fps, const Connect& connect, const Log& log) {
        int fd = open(device.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) return "cannot open " + device;
        struct Closer { int fd; std::vector<std::pair<void*, size_t>> maps; ~Closer() {
            int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            ioctl(fd, VIDIOC_STREAMOFF, &type);
            for (auto& [p, n] : maps) munmap(p, n);
            close(fd);
        } } closer{fd, {}};
        v4l2_format fmt{};
        fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        fmt.fmt.pix.width = w;
        fmt.fmt.pix.height = h;
        fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
        fmt.fmt.pix.field = V4L2_FIELD_ANY;
        if (ioctl(fd, VIDIOC_S_FMT, &fmt) != 0 || fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_MJPEG) return "camera refuses MJPEG";
        v4l2_streamparm parm{};
        parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        parm.parm.capture.timeperframe.numerator = 1;
        parm.parm.capture.timeperframe.denominator = fps;
        ioctl(fd, VIDIOC_S_PARM, &parm);
        v4l2_requestbuffers req{};
        req.count = 4;
        req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        req.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_REQBUFS, &req) != 0 || req.count < 2) return "camera buffers";
        for (unsigned i = 0; i < req.count; ++i) {
            v4l2_buffer b{};
            b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            b.memory = V4L2_MEMORY_MMAP;
            b.index = i;
            if (ioctl(fd, VIDIOC_QUERYBUF, &b) != 0) return "camera buffers";
            void* p = mmap(nullptr, b.length, PROT_READ, MAP_SHARED, fd, b.m.offset);
            if (p == MAP_FAILED) return "camera buffers";
            closer.maps.emplace_back(p, b.length);
            if (ioctl(fd, VIDIOC_QBUF, &b) != 0) return "camera buffers";
        }
        std::unique_ptr<TlsConn> conn = connect(&why_);
        if (!conn) return "connect: " + why_;
        char line[96];
        std::snprintf(line, sizeof line, "CAM w=%u h=%u fps=%u\n", fmt.fmt.pix.width, fmt.fmt.pix.height, fps);
        if (!conn->write_all(line)) return "connection";
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl(fd, VIDIOC_STREAMON, &type) != 0) return "camera stream on";
        log("{\"event\":\"camera\",\"capturing\":true,\"device\":\"" + device + "\",\"size\":\"" + std::to_string(fmt.fmt.pix.width) +
            "x" + std::to_string(fmt.fmt.pix.height) + "\",\"fps\":" + std::to_string(fps) + "}");
        uint64_t frames = 0, bytes = 0, tick = mono_ns();
        char drain[256];
        while (!stop_) {
            pollfd p[2] = {{fd, POLLIN, 0}, {conn->fd, POLLIN, 0}};
            if (poll(p, 2, 200) < 0 && errno != EINTR) return "poll";
            ssize_t n = conn->read(drain, sizeof drain);   // the host closing ends it
            if (n == 0 || n == -1) return "";
            if (!(p[0].revents & POLLIN)) continue;
            v4l2_buffer b{};
            b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            b.memory = V4L2_MEMORY_MMAP;
            if (ioctl(fd, VIDIOC_DQBUF, &b) != 0) continue;
            CamFrame h{CAM_MAGIC, b.bytesused, mono_ns()};
            bool ok = b.bytesused > 0 && b.bytesused <= CAM_MAX_FRAME &&
                      conn->write_all(std::string(reinterpret_cast<char*>(&h), sizeof h) +
                                      std::string(static_cast<char*>(closer.maps[b.index].first), b.bytesused), 2000);
            if (b.bytesused) { frames++; bytes += b.bytesused; }
            ioctl(fd, VIDIOC_QBUF, &b);
            if (!ok && b.bytesused) return "connection";
            uint64_t now = mono_ns();
            if (now - tick >= 1000000000ull) {
                log("{\"kind\":\"client_camera\",\"fps\":" + std::to_string(frames) + ",\"kbps\":" + std::to_string(bytes * 8 / 1000) + "}");
                frames = bytes = 0;
                tick = now;
            }
        }
        return "";
    }

    std::atomic<bool> stop_{true}, done_{true};
    std::thread th_;
    std::string why_;
};

}  // namespace fp
