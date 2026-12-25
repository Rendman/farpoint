// farpoint-capture: first piece of the Farpoint host service (M1).
//
// Consumes frames from farpoint-drm through /dev/farpoint-ctl, following the
// handoff contract in driver/linux/farpoint_drm_uapi.h: take a frame, read
// it, release it. In M1 "read" is a CPU readback of the dma-buf (labelled and
// timed as such); M2 replaces it with a GPU import into the encoder.
//
// Per output, once a second, it logs one JSON line:
//   frames, fps, inter-arrival wait (ms), hold time (ms), readback time (ms),
//   replaced and superseded counts, and the decoded frame counter (from the
//   pixel pattern drawn by farpoint-kmstest), with gaps and errors.
//
//   farpoint-capture [--connect LIST] [--disconnect LIST] [--seconds N]
//                    [--copy] [--snapshot DIR] [--quiet] [--event T:plug|unplug:N]...
//                    [--frame-log PATH]
//   LIST is comma-separated output indexes, e.g. 0,1. --event changes an
//   output's hotplug state T seconds into the run (the control device has a
//   single owner, so scheduled hotplug lives here). --frame-log writes one line
//   per frame: output seq counter id timestamp_ns (counter -1 = undecodable,
//   -2 = blank, i.e. no counter pattern on screen).
#include "../driver/linux/farpoint_drm_uapi.h"

#include <linux/dma-buf.h>
#include <drm_fourcc.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

volatile std::sig_atomic_t g_stop = 0;

using Clock = std::chrono::steady_clock;
double ms_since(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

// Must match farpoint-kmstest's pattern.
constexpr int CELL = 48, CELLS_X0 = 40, CELLS_Y0 = 40, CELLS_H = 80, NCELLS = 36;
inline int cell_width(uint32_t w) { int c = (int(w) - 2 * CELLS_X0) / NCELLS; return c < CELL ? c : CELL; }

struct Window {  // one-second statistics for an output
    uint64_t frames = 0, replaced = 0, superseded = 0, gaps = 0, decode_errors = 0, blank = 0, readbacks = 0;
    std::vector<double> wait_ms, hold_ms, readback_ms;
    int64_t first_counter = -1, last_counter = -1;
};

struct OutState {
    Window w;
    int64_t prev_counter = -1;
    Clock::time_point last_arrival{};
    bool seen = false;
    uint32_t mode_gen = 0;
    uint64_t total_frames = 0, total_gaps = 0, total_replaced = 0, total_superseded = 0, total_errors = 0;
    std::vector<uint8_t> snapshot;
    uint32_t snap_w = 0, snap_h = 0;
    bool snap_bgr = false;  // XBGR8888 byte order (R in the low byte)
};

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    double k = (v.size() - 1) * p / 100.0;
    size_t lo = size_t(k), hi = std::min(lo + 1, v.size() - 1);
    return v[lo] + (v[hi] - v[lo]) * (k - lo);
}

std::vector<unsigned> parse_list(const char* s) {
    std::vector<unsigned> out;
    for (const char* p = s; *p;) {
        out.push_back(std::strtoul(p, const_cast<char**>(&p), 10));
        if (*p == ',') ++p;
    }
    return out;
}

// Decode output id and counter from the cell row; -1 on failure, -2 if every
// cell is black (no pattern on screen, e.g. an empty desktop).
int64_t decode(const uint8_t* px, uint32_t pitch, uint32_t w, uint32_t h, int* out_id) {
    int cw = cell_width(w);
    if (cw < 12 || h < uint32_t(CELLS_Y0 + CELLS_H)) return -1;
    uint64_t bits = 0;
    uint32_t y = CELLS_Y0 + CELLS_H / 2;
    for (int k = 0; k < NCELLS; ++k) {
        uint32_t x = CELLS_X0 + k * cw + cw / 2;
        uint32_t v = *reinterpret_cast<const uint32_t*>(px + size_t(y) * pitch + size_t(x) * 4);
        uint32_t lum = ((v >> 16) & 0xFF) + ((v >> 8) & 0xFF) + (v & 0xFF);
        if (lum > 600) bits |= 1ull << (NCELLS - 1 - k);
        else if (lum > 120) return -1;  // neither black nor white: torn or wrong pattern
    }
    if (bits == 0) return -2;
    *out_id = int(bits >> 32);
    return int64_t(bits & 0xFFFFFFFFu);
}

void write_ppm(const std::string& path, const std::vector<uint8_t>& rgbx, uint32_t w, uint32_t h, bool bgr) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) { perror(path.c_str()); return; }
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    std::vector<uint8_t> row(size_t(w) * 3);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t v = *reinterpret_cast<const uint32_t*>(&rgbx[(size_t(y) * w + x) * 4]);
            uint8_t hi = (v >> 16) & 0xFF, lo = v & 0xFF;
            row[x * 3] = bgr ? lo : hi; row[x * 3 + 1] = (v >> 8) & 0xFF; row[x * 3 + 2] = bgr ? hi : lo;
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
}

}  // namespace

int main(int argc, char** argv) {
    double seconds = 0;
    bool copy = false, quiet = false;
    std::string snapdir, frame_log_path;
    std::vector<unsigned> connect, disconnect;
    struct Event { double t; bool plug; unsigned output; bool done = false; int phase_us = 0; };
    std::vector<Event> events;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--seconds" && i + 1 < argc) seconds = std::atof(argv[++i]);
        else if (a == "--connect" && i + 1 < argc) connect = parse_list(argv[++i]);
        else if (a == "--disconnect" && i + 1 < argc) disconnect = parse_list(argv[++i]);
        else if (a == "--copy") copy = true;
        else if (a == "--quiet") quiet = true;
        else if (a == "--snapshot" && i + 1 < argc) snapdir = argv[++i];
        else if (a == "--frame-log" && i + 1 < argc) frame_log_path = argv[++i];
        else if (a == "--event" && i + 1 < argc) {
            double t; char kind[16]; unsigned o; int us = 0;
            int nf = std::sscanf(argv[++i], "%lf:%15[a-z]:%u:%d", &t, kind, &o, &us);
            bool phase = nf == 4 && !std::strcmp(kind, "phase");
            if (!phase && (nf != 3 || (std::strcmp(kind, "plug") && std::strcmp(kind, "unplug")))) {
                std::fprintf(stderr, "bad --event %s (want T:plug:N, T:unplug:N or T:phase:N:US)\n", argv[i]);
                return 2;
            }
            events.push_back({t, std::strcmp(kind, "plug") == 0, o, false, phase ? us : 0});
        }
        else {
            std::fprintf(stderr, "usage: %s [--connect LIST] [--disconnect LIST] [--seconds N] [--copy] "
                                 "[--snapshot DIR] [--quiet] [--event T:plug|unplug:N] [--frame-log PATH]\n", argv[0]);
            return 2;
        }
    }
    std::signal(SIGINT, [](int) { g_stop = 1; });
    std::signal(SIGTERM, [](int) { g_stop = 1; });

    int ctl = open("/dev/farpoint-ctl", O_RDWR | O_CLOEXEC);
    if (ctl < 0) { perror("/dev/farpoint-ctl"); return 1; }
    FILE* frame_log = nullptr;
    if (!frame_log_path.empty() && !(frame_log = std::fopen(frame_log_path.c_str(), "w"))) {
        perror(frame_log_path.c_str());
        return 1;
    }
    for (unsigned o : connect) { farpoint_connect c{o, 1}; if (ioctl(ctl, FARPOINT_IOC_SET_CONNECTED, &c)) perror("connect"); }
    for (unsigned o : disconnect) { farpoint_connect c{o, 0}; if (ioctl(ctl, FARPOINT_IOC_SET_CONNECTED, &c)) perror("disconnect"); }

    farpoint_info info{};
    if (ioctl(ctl, FARPOINT_IOC_INFO, &info)) { perror("INFO"); return 1; }
    std::printf("{\"event\":\"start\",\"version\":%u,\"outputs\":%u}\n", info.version, info.num_outputs);
    std::array<OutState, FARPOINT_MAX_OUTPUTS> st{};
    std::vector<uint8_t> scratch;

    auto t0 = Clock::now(), tick = Clock::now();
    for (bool done = false; !done;) {
        // On the last pass, flush the partial window so totals match the kernel's counts.
        done = g_stop || (seconds > 0 && ms_since(t0) > seconds * 1000);
        for (auto& e : events)
            if (!e.done && ms_since(t0) >= e.t * 1000) {
                int rc;
                const char* what;
                if (e.phase_us) {
                    farpoint_phase ph{e.output, e.phase_us * 1000};
                    rc = ioctl(ctl, FARPOINT_IOC_ADJUST_PHASE, &ph);
                    what = "phase";
                } else {
                    farpoint_connect c{e.output, e.plug ? 1u : 0u};
                    rc = ioctl(ctl, FARPOINT_IOC_SET_CONNECTED, &c);
                    what = e.plug ? "plug" : "unplug";
                }
                std::printf("{\"t\":%.2f,\"event\":\"%s\",\"output\":%u,\"phase_us\":%d,\"ok\":%s}\n",
                            ms_since(t0) / 1000, what, e.output, e.phase_us, rc == 0 ? "true" : "false");
                e.done = true;
            }
        pollfd p{ctl, POLLIN, 0};
        int pr = poll(&p, 1, 250);
        if (pr < 0 && errno != EINTR) { perror("poll"); break; }
        while (pr > 0 && !g_stop) {
            farpoint_frame f{};
            if (ioctl(ctl, FARPOINT_IOC_GET_FRAME, &f)) {
                if (errno != EAGAIN) perror("GET_FRAME");
                break;
            }
            Clock::time_point got = Clock::now();
            OutState& s = st[f.output % FARPOINT_MAX_OUTPUTS];
            if (s.seen) s.w.wait_ms.push_back(std::chrono::duration<double, std::milli>(got - s.last_arrival).count());
            s.last_arrival = got;
            s.seen = true;
            if (f.mode_gen != s.mode_gen) { s.prev_counter = -1; s.mode_gen = f.mode_gen; }
            s.w.frames++;
            s.w.replaced += f.replaced_before;

            // --- CPU readback (M1 only; labelled in every log line) ---
            size_t len = size_t(f.offset) + size_t(f.pitch) * f.height;
            auto rb0 = Clock::now();
            void* map = mmap(nullptr, len, PROT_READ, MAP_SHARED, f.dmabuf_fd, 0);
            int64_t counter = -1;
            int id = -1;
            if (map != MAP_FAILED) {
                dma_buf_sync sync{DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
                ioctl(f.dmabuf_fd, DMA_BUF_IOCTL_SYNC, &sync);
                const uint8_t* px = static_cast<const uint8_t*>(map) + f.offset;
                // The cell decode only compares channel sums, so it works for either byte order.
                bool rgb32 = f.fourcc == DRM_FORMAT_XRGB8888 || f.fourcc == DRM_FORMAT_ARGB8888 ||
                             f.fourcc == DRM_FORMAT_XBGR8888 || f.fourcc == DRM_FORMAT_ABGR8888;
                if (rgb32) counter = decode(px, f.pitch, f.width, f.height, &id);
                if (copy || !snapdir.empty()) {
                    scratch.resize(size_t(f.width) * f.height * 4);
                    for (uint32_t y = 0; y < f.height; ++y)
                        std::memcpy(&scratch[size_t(y) * f.width * 4], px + size_t(y) * f.pitch, size_t(f.width) * 4);
                    if (!snapdir.empty()) {
                        s.snapshot = scratch; s.snap_w = f.width; s.snap_h = f.height;
                        s.snap_bgr = f.fourcc == DRM_FORMAT_XBGR8888 || f.fourcc == DRM_FORMAT_ABGR8888;
                    }
                }
                sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
                ioctl(f.dmabuf_fd, DMA_BUF_IOCTL_SYNC, &sync);
                munmap(map, len);
                s.w.readbacks++;
            }
            s.w.readback_ms.push_back(ms_since(rb0));
            close(f.dmabuf_fd);

            farpoint_release r{};
            r.frame_id = f.frame_id;
            if (ioctl(ctl, FARPOINT_IOC_RELEASE, &r) == 0) {
                s.w.hold_ms.push_back(r.held_ns / 1e6);
                s.w.superseded += r.superseded;
            }

            if (frame_log)
                std::fprintf(frame_log, "%u %llu %lld %d %llu\n", f.output, (unsigned long long)f.seq,
                             (long long)counter, id, (unsigned long long)f.timestamp_ns);
            if (counter == -2) {
                s.w.blank++;
            } else if (counter < 0 || id != int(f.output)) {
                s.w.decode_errors++;
            } else {
                if (s.prev_counter >= 0 && counter > s.prev_counter + 1) s.w.gaps += counter - s.prev_counter - 1;
                s.prev_counter = counter;
                if (s.w.first_counter < 0) s.w.first_counter = counter;
                s.w.last_counter = counter;
            }
        }
        if (ms_since(tick) >= 1000 || done) {
            double span = ms_since(tick) / 1000.0;
            tick = Clock::now();
            for (unsigned o = 0; o < info.num_outputs; ++o) {
                Window& w = st[o].w;
                OutState& s = st[o];
                s.total_frames += w.frames; s.total_gaps += w.gaps; s.total_replaced += w.replaced;
                s.total_superseded += w.superseded; s.total_errors += w.decode_errors;
                if (!quiet)
                    std::printf("{\"t\":%.1f,\"output\":%u,\"frames\":%llu,\"fps\":%.2f,\"counter\":[%lld,%lld],"
                                "\"gaps\":%llu,\"decode_errors\":%llu,\"blank\":%llu,\"replaced\":%llu,\"superseded\":%llu,"
                                "\"wait_ms_p50\":%.2f,\"wait_ms_max\":%.2f,\"hold_ms_p95\":%.3f,"
                                "\"cpu_readback\":true,\"readback_ms_p95\":%.3f}\n",
                                ms_since(t0) / 1000, o, (unsigned long long)w.frames, w.frames / span,
                                (long long)w.first_counter, (long long)w.last_counter, (unsigned long long)w.gaps,
                                (unsigned long long)w.decode_errors, (unsigned long long)w.blank,
                                (unsigned long long)w.replaced,
                                (unsigned long long)w.superseded, pct(w.wait_ms, 50),
                                w.wait_ms.empty() ? 0 : *std::max_element(w.wait_ms.begin(), w.wait_ms.end()),
                                pct(w.hold_ms, 95), pct(w.readback_ms, 95));
                w = Window{};
            }
            std::fflush(stdout);
        }
    }

    if (ioctl(ctl, FARPOINT_IOC_INFO, &info) == 0)
        for (unsigned o = 0; o < info.num_outputs; ++o) {
            const farpoint_output_info& oi = info.outputs[o];
            const OutState& s = st[o];
            std::printf("{\"event\":\"summary\",\"output\":%u,\"connected\":%u,\"active\":%u,\"mode\":\"%ux%u@%.3f\","
                        "\"mode_gen\":%u,\"edid_serial\":\"%08x\",\"captured\":%llu,\"counter_gaps\":%llu,"
                        "\"decode_errors\":%llu,\"replaced\":%llu,\"superseded\":%llu,\"kernel\":{\"commits\":%llu,"
                        "\"published\":%llu,\"delivered\":%llu,\"released\":%llu}}\n",
                        o, oi.connected, oi.active, oi.width, oi.height, oi.refresh_mhz / 1000.0, oi.mode_gen,
                        oi.edid_serial, (unsigned long long)s.total_frames, (unsigned long long)s.total_gaps,
                        (unsigned long long)s.total_errors, (unsigned long long)s.total_replaced,
                        (unsigned long long)s.total_superseded, (unsigned long long)oi.commits,
                        (unsigned long long)oi.published, (unsigned long long)oi.delivered,
                        (unsigned long long)oi.released);
        }
    if (!snapdir.empty())
        for (unsigned o = 0; o < info.num_outputs; ++o)
            if (!st[o].snapshot.empty())
                write_ppm(snapdir + "/output-" + std::to_string(o) + ".ppm", st[o].snapshot, st[o].snap_w, st[o].snap_h,
                          st[o].snap_bgr);
    if (frame_log) std::fclose(frame_log);
    close(ctl);
    return 0;
}
